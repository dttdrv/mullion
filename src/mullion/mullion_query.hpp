#pragma once

#include "Metal.hpp"
#include "mullion_diag.hpp"
#include "mullion_buffer.hpp"
#include "rc/util_rc_ptr.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace mullion {
class VisibilityResultOffsetBumpState {
public:
  // only the first 4096 counting segments of a pass store their counts (tests/native/visibility.swift and .txt);
  // later ones add to old contents or return zero. Apple documents only the offset limit
  static constexpr uint64_t kVisibilitySegments = 4096;
  // of those, what pipeline statistics may take while a pass is encoded, which its recording cannot count
  static constexpr uint64_t kPixelSegments = 1024, kRecordedSegments = kVisibilitySegments - kPixelSegments;

  void
  beginEncoder() {
    assert(!within_encoder);
    assert(!current_data_is_dirty);
    assert(!~previous_offset);
    within_encoder = true;
  }

  bool
  tryGetNextWriteOffset(bool has_active_occlusion_queries, uint64_t &offset) {
    assert(within_encoder);
    offset = getNextWriteOffset(has_active_occlusion_queries);
    if (offset == previous_offset) {
      return false;
    }
    previous_offset = offset;
    return true;
  }

  uint64_t
  getNextReadOffset() {
    if (within_encoder) {
      if (current_data_is_dirty) {
        current_data_is_dirty = false;
        return ++next_offset;
      }
    }
    assert(!current_data_is_dirty);
    return next_offset;
  }

  void
  endEncoder() {
    assert(within_encoder);
    within_encoder = false;
    previous_offset = ~0uLL;
    if (current_data_is_dirty) {
      next_offset++;
      current_data_is_dirty = false;
    }
  }

  uint64_t
  reset() {
    assert(!within_encoder && "encoder still active");
    assert(!current_data_is_dirty && "encoder still active");
    auto ret = next_offset;
    next_offset = 0;
    return ret;
  }

private:
  uint64_t
  getNextWriteOffset(bool has_active_occlusion_queries) {
    if (has_active_occlusion_queries) {
      current_data_is_dirty = true;
      return next_offset;
    }
    return ~0uLL;
  };

  bool within_encoder = false;
  bool current_data_is_dirty = false;
  uint64_t previous_offset = ~0uLL;
  uint64_t next_offset = 0;
};

struct VisibilityResultWindow {
#ifdef __i386__
  BufferPages pages;
#endif
  WMT::Reference<WMT::Buffer> buffer;
  const uint64_t *samples = nullptr;

  VisibilityResultWindow(WMT::Device device, uint64_t count) {
    WMTBufferInfo info{.length = count * sizeof(uint64_t), .options = WMTResourceHazardTrackingModeUntracked};
#ifdef __i386__
    pages = AllocateBufferPages(info);
    if (!pages)
      return;
    // visibility counts accumulate into the previous contents.
    std::memset(pages.get(), 0, count * sizeof(uint64_t));
#endif
    buffer = device.newBuffer(info);
    if (buffer)
      samples = static_cast<const uint64_t *>(info.memory.get());
  }
};

class VisibilityResultQuery {
public:
  bool pipeline_statistics = false;
  size_t active_index = SIZE_MAX;
  struct DrawStatistics {
    Rc<Buffer> page;
    uint32_t offset;
    bool clips;
  };
  std::vector<DrawStatistics> statistics;
  std::vector<std::pair<Rc<Buffer>, uint32_t>> dispatch_statistics;
  void
  incRef() {
    refcount_.fetch_add(1u, std::memory_order_acquire);
  }
  void
  decRef() {
    if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
      delete this;
  }

  void
  begin(uint64_t seqId, uint64_t offset) {
    seq_id_begin = seqId;
    occlusion_counter_begin = offset;
  }

  void end(uint64_t offset) { occlusion_counter_end = offset; }

  void
  issue(uint64_t seqId, bool ended, const std::vector<VisibilityResultWindow> &windows, const std::vector<uint64_t> &offsets,
        const std::vector<uint64_t> &pixel_segments) {
    assert(seqId >= seq_id_begin);
    auto first = seqId == seq_id_begin ? occlusion_counter_begin : 0;
    auto end = ended ? occlusion_counter_end : offsets.back();
    assert(first <= end);
    if (pipeline_statistics) {
      for (auto segment : pixel_segments)
        if (segment >= first && segment < end)
          accumulate(segment, segment + 1, windows, offsets);
    } else {
      accumulate(first, end, windows, offsets);
    }
    if (ended)
      ready_.store(true, std::memory_order_release);
  }

  HRESULT
  getValue(uint64_t *value) const {
    if (!ready_.load(std::memory_order_acquire))
      return S_FALSE;
    if (!accumulated_value_)
      return E_OUTOFMEMORY;
    *value = *accumulated_value_;
    return S_OK;
  }

private:
  void
  accumulate(uint64_t first, uint64_t end, const std::vector<VisibilityResultWindow> &windows, const std::vector<uint64_t> &offsets) {
    size_t window = 0;
    if (offsets.size() > 2 && first)
      window = std::upper_bound(offsets.begin(), offsets.end(), first) - offsets.begin() - 1;
    while (first < end && accumulated_value_) {
      auto data = windows[window].samples;
      if (!data) {
        accumulated_value_.reset();
        break;
      }
      auto stop = std::min(end, offsets[window + 1]);
      for (; first < stop; first++)
        *accumulated_value_ += data[first - offsets[window]];
      window++;
    }
  }

  std::optional<uint64_t> accumulated_value_ = 0;
  uint64_t seq_id_begin = 0;
  uint64_t occlusion_counter_begin = 0;
  uint64_t occlusion_counter_end = 0;
  std::atomic<bool> ready_ = false;
  std::atomic<uint32_t> refcount_ = {0u};
};

class VisibilityResultReadback {
public:
  VisibilityResultReadback(
      WMT::Device device, uint64_t seq_id, uint64_t num_results, std::vector<Rc<VisibilityResultQuery>> &&ended,
      const std::vector<Rc<VisibilityResultQuery>> &active, const std::vector<Rc<VisibilityResultQuery>> &active_statistics,
      std::vector<uint64_t> &&offsets, std::vector<uint64_t> &&pixel_segments
  ) :
      seq_id(seq_id),
      ended_count(ended.size()),
      queries(std::move(ended)),
      visibility_result_offsets(std::move(offsets)),
      pixel_segments(std::move(pixel_segments)) {
    // only the prefix publishes results, in End order (D3D11.3 20.3.5).
    if (num_results) {
      queries.insert(queries.end(), active.begin(), active.end());
      queries.insert(queries.end(), active_statistics.begin(), active_statistics.end());
    }
    visibility_result_offsets.push_back(num_results);
    for (size_t i = 0; i + 1 < visibility_result_offsets.size(); ++i)
      windows.emplace_back(device, visibility_result_offsets[i + 1] - visibility_result_offsets[i]);
  }
  ~VisibilityResultReadback() {
    for (size_t i = 0; i < queries.size(); i++)
      queries[i]->issue(seq_id, i < ended_count, windows, visibility_result_offsets, pixel_segments);
  }

  VisibilityResultReadback(const VisibilityResultReadback &) = delete;
  VisibilityResultReadback(VisibilityResultReadback &&) = delete;

  uint64_t seq_id;
  size_t ended_count;
  std::vector<Rc<VisibilityResultQuery>> queries;
  std::vector<uint64_t> visibility_result_offsets;
  // the segments whose samples are pixel shader runs, for pipeline statistics
  std::vector<uint64_t> pixel_segments;
  std::vector<VisibilityResultWindow> windows;
};

class TimestampQuery {
public:
  // Metal MTLCounters.h defines MTLCounterErrorValue as all bits set.
  static constexpr uint64_t kCounterErrorValue = UINT64_MAX;

  void
  incRef() {
    refcount_.fetch_add(1u, std::memory_order_acquire);
  }
  void
  decRef() {
    if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
      delete this;
  }

  HRESULT
  getValue(uint64_t *value) {
    auto status = status_.load(std::memory_order_acquire);
    if (status == S_OK)
      *value = cached_value_;
    return status;
  }

  void
  issue(uint64_t sampled_data) {
    cached_value_ = sampled_data;
    status_.store(sampled_data == kCounterErrorValue ? E_FAIL : S_OK, std::memory_order_release);
  }

private:
  uint64_t cached_value_ = 0;
  std::atomic<HRESULT> status_ = {S_FALSE};
  std::atomic<uint32_t> refcount_ = {0u};
};

using TimestampQueryList = std::vector<std::pair<Rc<TimestampQuery>, uint64_t>>;

class TimestampReadback {
public:
  TimestampReadback(
      WMT::Device device, uint64_t metal4_frequency, diag::TimestampSamples &pool, uint64_t num_samples,
      TimestampQueryList &&queries
  ) :
      queries_(std::move(queries)), pool_(pool), num_samples_(num_samples), metal4_frequency_(metal4_frequency) {
    samples_.push_back(pool_.Take(device, false, metal4_frequency_));
    if (!samples_.front())
      return;
    for (auto remaining = num_samples_; remaining > pool_.limit; remaining -= pool_.limit)
      samples_.push_back(pool_.Take(device, false, metal4_frequency_));
  }

  ~TimestampReadback() {
    std::vector<uint64_t> results(num_samples_, TimestampQuery::kCounterErrorValue);
    // CPU resolution follows GPU completion (Apple, Converting a GPU's counter data into a readable format).
    if (completed)
      for (const auto &[index, source] : ranges_) {
        auto count = source.end_of_encoder_sample_index - source.start_of_encoder_sample_index + 1;
        WMT::CounterSampleBuffer{source.sample_buffer}.resolveCounterRange(
            source.start_of_encoder_sample_index, count, results.data() + index, count * sizeof(uint64_t)
        );
        if (metal4_frequency_)
          for (auto &time : std::span(results).subspan(index, count))
            time = diag::TimestampSamples::Nanoseconds(time, metal4_frequency_);
      }
    for (const auto &[query, sample_index] : queries_)
      query->issue(results[sample_index]);
    for (auto &samples : samples_)
      if (samples)
        pool_.Return(std::move(samples));
  }

  TimestampReadback(const TimestampReadback &) = delete;
  TimestampReadback(TimestampReadback &&) = delete;

  // the GPU finished the samples' passes
  bool completed = false;

  WMTSampleBufferAttachmentInfo
  sampleBuffer(uint64_t index) {
    return {samples_.front() ? samples_[index / pool_.limit].handle : 0,
            ~0ull /* MTLCounterDontSample */, index % pool_.limit};
  }

  void
  resolve(uint64_t index, WMTSampleBufferAttachmentInfo source, bool single) {
    if (!source.sample_buffer)
      return;
    auto count = single ? 1 : index % pool_.limit + 1;
    if (!single && count != pool_.limit && index + 1 != num_samples_)
      return;
    source.start_of_encoder_sample_index = source.end_of_encoder_sample_index + 1 - count;
    ranges_.push_back({index + 1 - count, source});
  }

private:
  TimestampQueryList queries_;
  diag::TimestampSamples &pool_;
  std::vector<WMT::Reference<WMT::CounterSampleBuffer>> samples_;
  std::vector<std::pair<uint64_t, WMTSampleBufferAttachmentInfo>> ranges_;
  uint64_t num_samples_;
  // 0 on Metal 3
  uint64_t metal4_frequency_;
};

class TimestampQueryState {
public:
  TimestampQueryState(WMT::Device device) : device_(device) {}

  uint64_t
  addQuery(Rc<TimestampQuery> &&query) {
    queries_.emplace_back(std::move(query), num_samples_);
    return num_samples_++;
  }

  void
  coalesceQuery(Rc<TimestampQuery> &&query) {
    assert(num_samples_);
    queries_.emplace_back(std::move(query), num_samples_ - 1);
  }

  std::unique_ptr<TimestampReadback>
  flush(uint64_t metal4_frequency, diag::TimestampSamples &pool) {
    if (num_samples_ == 0)
      return {};

    auto ret = std::make_unique<TimestampReadback>(device_, metal4_frequency, pool, num_samples_, std::move(queries_));
    num_samples_ = 0;
    queries_ = {};
    return ret;
  }

private:
  uint64_t num_samples_ = 0;
  TimestampQueryList queries_;
  WMT::Device device_;
};

struct QueryReadbacks {
  std::unique_ptr<VisibilityResultReadback> visibility;
  std::unique_ptr<TimestampReadback> timestamp;
  std::vector<const uint64_t *> omitted;
  // the events of a Metal 4 queue's operations, which it is not documented to keep
  std::vector<WMT::Reference<WMT::Event>> events;
};

} // namespace mullion
