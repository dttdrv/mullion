// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace mullion {

constexpr unsigned kAsyncRingSlots = 5;
constexpr unsigned kMinAsyncRingSlots = 4;

constexpr unsigned
ChooseAsyncRingSlotCount(uint64_t bytes_per_slot, uint64_t recommended_max_working_set) {
  // at most a thirty-second of the working set for the full ring, without overflowing the product
  return bytes_per_slot > recommended_max_working_set / 32 / kAsyncRingSlots ? kMinAsyncRingSlots : kAsyncRingSlots;
}

// the two events are timelines, one per queue. the producer submits writes in reservation order. a completed write
// may replace an older completed write, but only the consumer's event releases a texture it has started reading
class AsyncPresentRing {
public:
  enum class State { Free, Writing, Submitted, Ready, Presenting };

  struct Slot {
    unsigned index;
    uint64_t generation;
    uint64_t ready_serial;
    uint64_t done_serial;
    uint64_t present_id = 0;
  };

  struct Claim {
    std::optional<Slot> slot;
    uint64_t wait_ready = 0;
  };

  explicit AsyncPresentRing(unsigned count = kAsyncRingSlots) {
    resetBarrier(std::clamp(count, kMinAsyncRingSlots, kAsyncRingSlots));
  }

  unsigned
  slotCount() const {
    return count_;
  }

  uint64_t
  highestAcceptedSerial() const {
    return highest_accepted_serial_;
  }

  State
  state(unsigned index) const {
    return slots_[index].state;
  }

  std::optional<Slot>
  acquireSlot(uint64_t ready_signaled, uint64_t done_signaled) {
    reclaim(ready_signaled, done_signaled);
    for (unsigned n = 0; n < count_; n++) {
      unsigned i = next_;
      next_ = (next_ + 1) % count_;
      if (slots_[i].state == State::Free) {
        slots_[i] = {{i, generation_, ++ready_serial_, 0, 0}, State::Writing};
        return slots_[i].slot;
      }
    }
    return {};
  }

  bool
  isWriting(const Slot &slot) const {
    return matches(slot, State::Writing);
  }

  bool
  publishSlot(const Slot &slot, uint64_t present_id = 0) {
    if (!transition(slot, State::Writing, State::Submitted))
      return false;
    slots_[slot.index].slot.present_id = present_id;
    return true;
  }

  bool
  abortSlot(const Slot &slot) {
    return transition(slot, State::Writing, State::Free);
  }

  // no command buffer was committed for this claim (for example, nextDrawable timed out).
  // keep the newest completed frame eligible for retry until a newer frame wins, unless the caller drops it
  bool
  cancelPresent(const Slot &slot, bool retain = true) {
    if (!matches(slot, State::Presenting))
      return false;
    auto &entry = slots_[slot.index];
    entry.slot.done_serial = 0;
    entry.state = retain && entry.slot.ready_serial == highest_accepted_serial_ ? State::Ready : State::Free;
    return true;
  }

  void
  reclaim(uint64_t ready_signaled, uint64_t done_signaled) {
    for (auto &[slot, state] : slots_) {
      if (state == State::Presenting && slot.done_serial <= done_signaled)
        state = State::Free;
      if (state == State::Submitted && slot.ready_serial <= ready_signaled) {
        state = State::Ready;
        highest_accepted_serial_ = std::max(highest_accepted_serial_, slot.ready_serial);
      }
    }
    // keep the high water mark even after the newest frame has been claimed or retired
    for (auto &[slot, state] : slots_)
      if (state == State::Ready && slot.ready_serial < highest_accepted_serial_)
        state = State::Free;
  }

  uint64_t
  oldestSubmitted(uint64_t after = 0) const {
    uint64_t oldest = 0;
    for (const auto &[slot, state] : slots_)
      if (state == State::Submitted && slot.ready_serial > after && (!oldest || slot.ready_serial < oldest))
        oldest = slot.ready_serial;
    return oldest;
  }

  struct ReclaimTarget {
    uint64_t done_serial = 0;
    uint64_t ready_serial = 0;
  };

  ReclaimTarget
  nextReclaimable() const {
    ReclaimTarget target;
    bool has_ready = false;
    for (const auto &[slot, state] : slots_) {
      if (state == State::Presenting && (!target.done_serial || slot.done_serial < target.done_serial))
        target.done_serial = slot.done_serial;
      if (state == State::Ready)
        has_ready = true;
    }
    // without a ready frame the first completion only fills that role. the next one frees its texture
    auto first = oldestSubmitted();
    if (first)
      target.ready_serial = has_ready ? first : oldestSubmitted(first);
    return target;
  }

  Claim
  claimForPresent(uint64_t ready_signaled, uint64_t done_signaled) {
    reclaim(ready_signaled, done_signaled);
    for (auto &[slot, state] : slots_) {
      if (state == State::Ready) {
        state = State::Presenting;
        slot.done_serial = ++done_serial_;
        return {slot, 0};
      }
    }
    return {{}, oldestSubmitted()};
  }

  // the claim waited for a drawable, and nothing reads its frame yet: the one completed since takes its place
  template <typename Fits>
  bool
  renewClaim(Slot &claim, uint64_t ready_signaled, uint64_t done_signaled, Fits &&fits) {
    // a resize or direct present can retire this generation during nextDrawable
    if (!matches(claim, State::Presenting))
      return false;
    reclaim(ready_signaled, done_signaled);
    for (auto &[slot, state] : slots_) {
      if (state == State::Ready && fits(slot)) {
        slot.done_serial = claim.done_serial;
        state = State::Presenting;
        slots_[claim.index].state = State::Free;
        claim = slot;
        break;
      }
    }
    return true;
  }

  // the caller drains both queues before reusing the storage. the events outlive a generation
  void
  resetBarrier(unsigned count = 0) {
    if (count)
      count_ = std::clamp(count, kMinAsyncRingSlots, kAsyncRingSlots);
    generation_++;
    highest_accepted_serial_ = 0;
    next_ = 0;
    slots_ = {};
  }

private:
  bool
  matches(const Slot &slot, State state) const {
    if (slot.generation != generation_ || slot.index >= count_)
      return false;
    const auto &entry = slots_[slot.index];
    return entry.state == state && entry.slot.ready_serial == slot.ready_serial &&
           entry.slot.done_serial == slot.done_serial;
  }

  bool
  transition(const Slot &slot, State from, State to) {
    if (!matches(slot, from))
      return false;
    slots_[slot.index].state = to;
    return true;
  }

  struct Entry {
    Slot slot{};
    State state = State::Free;
  };
  std::array<Entry, kAsyncRingSlots> slots_{};
  unsigned count_ = kAsyncRingSlots;
  unsigned next_ = 0;
  uint64_t generation_ = 0;
  uint64_t ready_serial_ = 0;
  uint64_t done_serial_ = 0;
  uint64_t highest_accepted_serial_ = 0;
};

} // namespace mullion
