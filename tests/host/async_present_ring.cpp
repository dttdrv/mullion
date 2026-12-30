// DXGI flip model, IDXGISwapChain::Present, "Flip presentation model": interval zero permits discarding a frame
// superseded by another. Mullion's async policy keeps the latest completed frame. a GPU write owns its texture
// until ready, a GPU read until done, independent of when the display scans it out.
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present
// the displayed frame keeps the present ID assigned at submission
// https://learn.microsoft.com/windows/win32/direct3ddxgi/dxgi-flip-model
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "../../src/mullion/mullion_async_ring.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>

using mullion::AsyncPresentRing;
using mullion::ChooseAsyncRingSlotCount;
using State = AsyncPresentRing::State;

static unsigned checks;

static void
check(bool ok, const char *what, uint64_t frame = 0) {
  checks++;
  if (!ok) {
    printf("failed: wrong result at check %u, frame %llu: %s\n", checks, static_cast<unsigned long long>(frame), what);
    std::exit(1);
  }
}

static void
supersession() {
  // all writes complete before the worker makes its first claim
  for (unsigned count : {2u, mullion::kAsyncRingSlots}) {
    AsyncPresentRing ring;
    for (unsigned id = 1; id <= count; id++) {
      auto slot = ring.acquireSlot(0, 0);
      check(slot && ring.isWriting(*slot) && !slot->present_id, "new write already numbered", id);
      check(ring.publishSlot(*slot, id), "publish before first claim", id);
      check(!ring.isWriting(*slot) && !ring.publishSlot(*slot, id + 1), "renumbered a submission", id);
    }
    auto claim = ring.claimForPresent(count, 0);
    check(claim.slot && claim.slot->present_id == count, "claimed the wrong present ID", count);
    check(claim.slot->index == count - 1 && claim.slot->done_serial == 1, "wrong first read", count);
    for (unsigned i = 0; i < count - 1; i++)
      check(ring.state(i) == State::Free, "superseded frame still held", i + 1);

    auto aborted = ring.acquireSlot(count, 0);
    check(aborted && !aborted->present_id && ring.abortSlot(*aborted), "abort inherited a present ID");
    check(!ring.isWriting(*aborted) && !ring.publishSlot(*aborted, count + 1), "published an aborted write");
    auto next = ring.acquireSlot(count, 0);
    check(next && !next->present_id && ring.publishSlot(*next, count + 1), "publish after abort");
    auto shown = ring.claimForPresent(next->ready_serial, claim.slot->done_serial);
    check(shown.slot && shown.slot->present_id == count + 1, "abort changed the next present ID");
  }
}

static void
completion(unsigned count) {
  // an interval-one present advances the submission number without signalling either ring event
  constexpr uint64_t baseline = 1;
  // every prefix of a full producer queue may be complete when either the producer or consumer reclaims it
  for (unsigned ready = 0; ready <= count; ready++) {
    AsyncPresentRing ring(count);
    check(ring.slotCount() == count, "ring size");
    for (unsigned i = 0; i < count; i++) {
      auto slot = ring.acquireSlot(0, 0);
      check(slot && slot->index == i && slot->ready_serial == i + 1, "reservation");
      check(ring.state(i) == State::Writing && ring.publishSlot(*slot, baseline + i + 1), "publish");
      check(!ring.abortSlot(*slot) && !ring.publishSlot(*slot), "submitted write accepted twice");
    }
    check(!ring.acquireSlot(0, 0), "reused an incomplete write");
    auto waiting = ring.claimForPresent(0, 0);
    check(!waiting.slot && waiting.wait_ready == 1, "did not wait for the oldest submission");
    ring.reclaim(ready, 0);
    for (unsigned i = 0; i < count; i++) {
      State expected = i >= ready ? State::Submitted : State::Free;
      if (i + 1 == ready)
        expected = State::Ready;
      check(ring.state(i) == expected, "wrong ownership after reclaim", i + 1);
    }
    auto claim = ring.claimForPresent(ready, 0);
    if (!ready) {
      check(!claim.slot && claim.wait_ready == 1, "claimed an unfinished frame");
      continue;
    }
    check(claim.slot && claim.slot->ready_serial == ready && !claim.wait_ready, "did not claim the latest completion");
    auto slot = *claim.slot;
    check(slot.present_id == baseline + ready, "wrong present ID for the completed prefix", ready);
    check(slot.done_serial == 1 && ring.state(slot.index) == State::Presenting, "unprotected GPU read");
    auto next = ring.claimForPresent(ready, 0);
    check(!next.slot && next.wait_ready == (ready == count ? 0 : ready + 1), "wrong next wait");
    for (unsigned i = 1; i < ready; i++) {
      auto free = ring.acquireSlot(ready, 0);
      check(free && free->index < ready - 1, "superseded texture unavailable");
    }
    check(!ring.acquireSlot(ready, 0), "reused a texture still on the GPU");
    auto recycled = ring.acquireSlot(ready, slot.done_serial);
    check(recycled && recycled->index == slot.index, "GPU read complete, still waiting for display");
    check(!recycled->present_id, "reused a retired present ID");
    check(!ring.cancelPresent(slot) && ring.abortSlot(*recycled), "stale cancellation changed a new write");
  }
}

static void
backpressure(unsigned count) {
  // rotate the physical slots so neither timeline's minimum is tied to an array index
  for (unsigned offset = 0; offset < count; offset++) {
    AsyncPresentRing ring(count);
    auto abort = [&] {
      auto slot = ring.acquireSlot(0, 0);
      check(slot && ring.abortSlot(*slot) && ring.state(slot->index) == State::Free, "abort leaked a reservation");
      check(!ring.highestAcceptedSerial(), "abort counted as a completion");
    };
    for (unsigned i = 0; i < offset; i++)
      abort();
    std::array<AsyncPresentRing::Slot, mullion::kAsyncRingSlots> slots{};
    for (unsigned i = 0; i < count; i++) {
      if (i == 1)
        abort(); // the next submitted serial need not be consecutive
      auto slot = ring.acquireSlot(0, 0);
      check(slot && ring.publishSlot(*slot), "fill the ring");
      slots[i] = *slot;
    }
    for (unsigned i = 0; i < count; i++) {
      // i presenting, the rest submitted. completing the oldest write alone must leave the ring full
      uint64_t done = i ? 1 : 0;
      uint64_t superseding = i + 1 < count ? slots[i + 1].ready_serial : 0;
      auto pending = ring.nextReclaimable();
      check(pending.done_serial == done && pending.ready_serial == superseding, "wrong full ring wait", i);
      check(!ring.acquireSlot(slots[i].ready_serial, 0), "reused the only completed write", i);
      auto ready = ring.nextReclaimable();
      check(ready.done_serial == done && ready.ready_serial == superseding, "wrong wait with a ready frame", i);
      if (superseding) {
        auto copy = ring;
        auto freed = copy.acquireSlot(superseding, 0);
        check(freed && freed->index == slots[i].index, "superseding completion did not release the ready frame", i);
      }
      auto claim = ring.claimForPresent(slots[i].ready_serial, 0);
      check(claim.slot && claim.slot->done_serial == i + 1, "claim for pending read", i);
    }
    // a single signal can retire several reads, even across the end of the array
    for (unsigned done = 0; done <= count; done++) {
      auto copy = ring;
      copy.reclaim(slots[count - 1].ready_serial, done);
      auto target = copy.nextReclaimable();
      check(!target.ready_serial && target.done_serial == (done < count ? done + 1 : 0), "wrong next read", done);
      for (unsigned i = 0; i < count; i++)
        check(copy.state(slots[i].index) == (i < done ? State::Free : State::Presenting), "wrong read retired", i);
    }
  }
}

static void
barrier() {
  AsyncPresentRing ring;
  auto late = ring.acquireSlot(0, 0);
  auto newest = ring.acquireSlot(0, 0);
  check(late && newest && ring.publishSlot(*newest), "reserve delayed publication");
  auto first = ring.claimForPresent(newest->ready_serial, 0);
  check(first.slot && first.slot->index == newest->index, "newer frame unavailable");
  check(ring.publishSlot(*late), "late publication lost");
  auto stale = ring.claimForPresent(newest->ready_serial, first.slot->done_serial);
  check(!stale.slot && ring.state(late->index) == State::Free, "regressed after the newer frame retired");

  auto previous = ring.acquireSlot(2, 1);
  check(previous && ring.publishSlot(*previous), "write before resize");
  auto showing = ring.claimForPresent(previous->ready_serial, 1);
  check(showing.slot && showing.slot->done_serial > first.slot->done_serial, "done timeline regressed");
  constexpr uint64_t id = (1ull << 32) + 1;
  auto submitted = ring.acquireSlot(3, 1);
  check(submitted && ring.publishSlot(*submitted, id - 1), "submission before resize");
  auto writing = ring.acquireSlot(3, 1);
  check(writing.has_value(), "reservation before resize");
  check(ring.highestAcceptedSerial() == previous->ready_serial, "lost the high water mark");
  ring.resetBarrier(4);
  check(!ring.highestAcceptedSerial(), "carried the high water mark into another generation");
  for (unsigned i = 0; i < 4; i++)
    check(ring.state(i) == State::Free, "barrier did not clear ownership", i);
  auto current = ring.acquireSlot(0, 0);
  check(
      current && current->generation > writing->generation && current->ready_serial > writing->ready_serial,
      "resize reused generation or event value"
  );
  check(!current->present_id && ring.isWriting(*current), "resize retained a present ID");
  auto invalid = [&](AsyncPresentRing::Slot slot) {
    check(!ring.isWriting(slot) && !ring.publishSlot(slot, 1) && !ring.abortSlot(slot), "invalid reservation accepted");
  };
  invalid(*writing);
  auto old = *current;
  old.generation = writing->generation;
  invalid(old);
  old = *current;
  old.index = ring.slotCount();
  invalid(old);
  old = *current;
  old.ready_serial--;
  invalid(old);
  old = *current;
  old.done_serial++;
  invalid(old);
  check(!ring.cancelPresent(*showing.slot) && ring.publishSlot(*current, id), "stale completion after resize");
  auto waiting = ring.claimForPresent(submitted->ready_serial, showing.slot->done_serial);
  check(!waiting.slot && waiting.wait_ready == current->ready_serial, "old signal satisfied new wait");
  auto fresh = ring.claimForPresent(current->ready_serial, showing.slot->done_serial);
  check(fresh.slot && fresh.slot->done_serial > showing.slot->done_serial, "resize reset the done timeline");
  check(fresh.slot->present_id == id, "lost the new generation's present ID");
  check(ring.cancelPresent(*fresh.slot) && ring.state(current->index) == State::Ready, "drawable timeout dropped the newest frame");
  check(!ring.cancelPresent(*fresh.slot), "duplicate cancellation succeeded");
  auto retried = ring.claimForPresent(current->ready_serial, fresh.slot->done_serial);
  check(
      retried.slot && retried.slot->index == current->index && retried.slot->present_id == id &&
          retried.slot->done_serial > fresh.slot->done_serial,
      "retry lost the newest frame or reused done serial"
  );
  check(
      ring.cancelPresent(*retried.slot, false) && ring.state(current->index) == State::Free,
      "drop cancellation leaked a slot"
  );
  auto aborted = ring.acquireSlot(current->ready_serial, showing.slot->done_serial);
  check(aborted && ring.abortSlot(*aborted), "abort after presentation");
  check(ring.highestAcceptedSerial() == current->ready_serial, "abort changed the high water mark");
  ring.resetBarrier(0);
  check(ring.slotCount() == 4 && !ring.highestAcceptedSerial(), "barrier changed the reduced budget");
  ring.resetBarrier(5);
  check(ring.slotCount() == 5 && ring.state(4) == State::Free, "barrier did not restore the full budget");
}

static void
wraparound(unsigned count) {
  AsyncPresentRing ring(count);
  uint64_t done = 0;
  for (unsigned frame = 1; frame <= 10000; frame++) {
    // each read lasts until just before its texture is needed again
    if (frame > count) {
      check(!ring.acquireSlot(frame - 1, done), "overwrote a pending read", frame);
      done++;
    }
    auto slot = ring.acquireSlot(frame - 1, done);
    check(slot && slot->index == (frame - 1) % count && slot->ready_serial == frame, "wrong write on wrap", frame);
    check(ring.publishSlot(*slot), "publish on wrap", frame);
    auto wait = ring.claimForPresent(frame - 1, done);
    check(!wait.slot && wait.wait_ready == frame, "read before signal on wrap", frame);
    auto claim = ring.claimForPresent(frame, done);
    check(
        claim.slot && claim.slot->index == slot->index && claim.slot->done_serial == frame, "wrong read on wrap", frame
    );
  }
  ring.reclaim(10000, 10000);
  for (unsigned i = 0; i < count; i++)
    check(ring.state(i) == State::Free, "slot leaked after wrap", i);
}

static void
cancelRetry() {
  AsyncPresentRing ring(4);
  auto first = ring.acquireSlot(0, 0);
  check(first && ring.publishSlot(*first, 10), "publish first frame for retry");
  auto claim1 = ring.claimForPresent(first->ready_serial, 0);
  check(claim1.slot && claim1.slot->present_id == 10 && ring.state(first->index) == State::Presenting, "claim first");

  // newest completed frame stays Ready across a drawable timeout and ignores done signals
  check(ring.cancelPresent(*claim1.slot) && ring.state(first->index) == State::Ready, "newest cancel did not retain");
  check(!ring.cancelPresent(*claim1.slot), "stale pre-retry cancel succeeded");
  ring.reclaim(first->ready_serial, claim1.slot->done_serial + 10);
  check(ring.state(first->index) == State::Ready, "done signal freed a retained Ready frame");

  // reclaiming again returns the exact same frame with a higher done_serial
  auto claim2 = ring.claimForPresent(first->ready_serial, claim1.slot->done_serial + 10);
  check(
      claim2.slot && claim2.slot->index == first->index && claim2.slot->ready_serial == first->ready_serial &&
          claim2.slot->present_id == 10 && claim2.slot->done_serial > claim1.slot->done_serial,
      "retry claim changed frame identity or did not advance done_serial"
  );
  check(!ring.cancelPresent(*claim1.slot), "older claim cancelled the retried slot");

  // while a newer frame is still Submitted, cancelling the current newest keeps it Ready until the newer completes
  auto second = ring.acquireSlot(first->ready_serial, 0);
  check(second && ring.publishSlot(*second, 11), "publish newer submitted frame");
  check(ring.cancelPresent(*claim2.slot) && ring.state(first->index) == State::Ready, "uncompleted newer dropped retry");
  auto third = ring.acquireSlot(first->ready_serial, 0);
  auto fourth = ring.acquireSlot(first->ready_serial, 0);
  check(third && fourth && ring.publishSlot(*third, 12) && ring.publishSlot(*fourth, 13), "fill remaining slots");
  check(!ring.acquireSlot(first->ready_serial, 0), "ring with retained Ready and 3 Submitted should be full");
  auto target = ring.nextReclaimable();
  check(target.ready_serial == second->ready_serial && !target.done_serial, "retained Ready did not target oldestSubmitted");

  // once the newer frame completes, reclaim supersedes and frees the retained retry slot
  ring.reclaim(second->ready_serial, 0);
  check(ring.state(first->index) == State::Free && ring.state(second->index) == State::Ready, "newer did not supersede retry");

  // cancelling an older Presenting frame after a newer frame has already been accepted frees it immediately
  auto claim_second = ring.claimForPresent(second->ready_serial, 0);
  check(claim_second.slot && claim_second.slot->present_id == 11, "claim second");
  ring.reclaim(third->ready_serial, 0);
  check(ring.highestAcceptedSerial() == third->ready_serial && ring.state(third->index) == State::Ready, "accept third");
  check(
      ring.cancelPresent(*claim_second.slot) && ring.state(second->index) == State::Free,
      "superseded Presenting frame was retained instead of freed"
  );

  // resetBarrier invalidates an in-flight claim so a late cancel is a no-op
  auto claim_third = ring.claimForPresent(third->ready_serial, 0);
  check(claim_third.slot && claim_third.slot->present_id == 12, "claim third");
  ring.resetBarrier(0);
  check(!ring.cancelPresent(*claim_third.slot) && ring.state(third->index) == State::Free, "cancel after barrier modified ring");
}

int
main() {
  check(AsyncPresentRing().slotCount() == 5 && AsyncPresentRing(0).slotCount() == 4, "default and minimum");
  constexpr uint64_t bytes = 3840ull * 2160 * 8;
  constexpr uint64_t threshold = bytes * 5 * 32;
  check(ChooseAsyncRingSlotCount(bytes, threshold - 1) == 4, "over budget");
  check(ChooseAsyncRingSlotCount(bytes, threshold) == 5, "exact budget");
  check(ChooseAsyncRingSlotCount(bytes, threshold + 1) == 5, "under budget");
  check(ChooseAsyncRingSlotCount(UINT64_MAX / 5 + 1, UINT64_MAX) == 4, "byte count overflow");
  supersession();
  for (unsigned count : {4u, 5u}) {
    completion(count);
    backpressure(count);
    wraparound(count);
  }
  barrier();
  cancelRetry();
  printf("passed: %u checks\n", checks);
}
