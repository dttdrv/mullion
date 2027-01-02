// contract: a write waits for every earlier reader. a render pass can record its fragment read
// before its vertex write. the older readers still matter, and multiple readers prevent discarding a store.
// a wait can name only a previous encoder. the dependency window covers the rest through earlier waits.
#include "../../src/mullion/mullion_deptrack.hpp"
#include <bitset>
#include <cstdio>

using namespace mullion;

static unsigned
readers() {
  unsigned wrong = 0;
  for (auto density : {1, 2, kLane - 1, kLane + 1}) {
    GenericAccessTracker tracker;
    for (int n = 0; n <= 2 * kLane; ++n) {
      EncoderId first = kParityLane + EncoderId(n) * kParityLane * kLane;
      auto write = first + n * density;
      FenceSet waits;
      EncoderBarrierState barriers;
      for (auto id = first; id < write; id += density) {
        tracker.accessShared(id, waits, barriers);
        tracker.accessShared(id, waits, barriers);
        wrong += tracker.lastAlone() != (id == first ? first : 0);
      }
      tracker.accessSharedPreRaster(write, waits, barriers);
      tracker.accessSharedFragment(write + 1, waits, barriers);
      wrong += tracker.lastAlone() != 0;
      waits = {};
      tracker.accessExclusivePreRaster(write, waits, barriers, false);
      for (int distance = 1; distance < kParityLane; ++distance) {
        const auto id = write - distance;
        const bool reader = distance < kLane && id >= first && (id - first) % density == 0;
        if (reader != waits.test(id)) {
          if (!wrong)
            printf("wrong: %d readers spaced by %d, wait at distance %d is %d\n", n, density, distance, !reader);
          ++wrong;
        }
      }
      wrong += tracker.readSinceWrite() || tracker.lastAlone() != write;
    }
  }
  return wrong;
}

// a later write must wait for the pixel read, including when both stages revisit the same resource.
static unsigned
fragment_after_write() {
  unsigned wrong = 0;
  for (int draws : {1, 2}) {
    GenericAccessTracker tracker;
    FenceLocalityCheck scheduler;
    EncoderBarrierState barriers;
    FenceSet vertices, pixels, next;
    constexpr EncoderId pass = kParityLane;
    for (int i = 0; i < draws; ++i) {
      tracker.accessExclusivePreRaster(pass, vertices, barriers, false);
      tracker.accessSharedFragment(pass + 1, pixels, barriers);
    }
    scheduler.collectAndSimplifyWaits(vertices, pass, false);
    scheduler.collectAndSimplifyWaits(pixels, pass + 1, true);
    tracker.accessExclusive(pass + 2, next, barriers, true);
    auto waits = scheduler.collectAndSimplifyWaits(next, pass + 2, false);
    if (!waits.test(pass + 1) || waits.test(pass)) {
      printf("wrong: after %d draws the next writer waits on vertex %d, fragment %d\n", draws,
             int(waits.test(pass)), int(waits.test(pass + 1)));
      ++wrong;
    }
  }
  return wrong;
}

enum class History { Independent, Sparse, Dense, Render, Mixed };

static unsigned
dependencies(History history) {
  constexpr unsigned count = kParityLane * 4;
  FenceLocalityCheck scheduler;
  std::array<std::bitset<count>, count> ancestors{}, reference{};
  std::bitset<count> older;
  unsigned missing = 0, unissued = 0, early = 0, redundant = 0, total = 0;
  for (unsigned i = 0; i < count; ++i) {
    if (i >= kLane)
      older.set(i - kLane);
    auto &required = reference[i];
    required = older;
    FenceSet direct;
    const bool fragment = (history == History::Render && (i & 1)) || (history == History::Mixed && i % 3 == 2);
    if (fragment) {
      required.set(i - 1);
      required |= reference[i - 1];
    }
    for (unsigned d = 1; d <= i && d < kLane; ++d) {
      if (history == History::Dense || (history == History::Sparse && (i + d * d) % kLane == 1) ||
          (history == History::Render && d == kLane / 2) ||
          (history == History::Mixed && (i * 3 + d * d) % kLane < i % kLane)) {
        direct.set(kParityLane + i - d);
        required.set(i - d);
        required |= reference[i - d];
      }
    }
    auto waits = scheduler.collectAndSimplifyWaits(direct, kParityLane + i, fragment);
    std::bitset<count> explicit_edges, implied;
    auto reached = [&](unsigned prior) {
      ancestors[i].set(prior);
      ancestors[i] |= ancestors[prior];
      implied |= reference[prior];
    };
    if (fragment)
      reached(i - 1);
    waits.forEach([&](unsigned slot) {
      ++total;
      auto distance = 1 + (i + kParityLane - 1 - slot) % kParityLane;
      if (distance > i)
        ++unissued;
      else {
        explicit_edges.set(i - distance);
        reached(i - distance);
      }
    });
    redundant += (explicit_edges & implied).count();
    redundant += fragment && explicit_edges.test(i - 1);
    missing += (required & ~ancestors[i]).count();
    early += (ancestors[i] & ~required).count();
  }
  printf("schedule %u, %u encoders, %u waits, %u unissued, %u missing, %u unnecessarily ordered, %u redundant\n",
         unsigned(history), count, total, unissued, missing, early, redundant);
  return unissued + missing + early + redundant;
}

int
main() {
  printf("resource tracker %zu bytes\n", sizeof(GenericAccessTracker));
  auto wrong = readers() + fragment_after_write();
  for (auto history : {History::Independent, History::Sparse, History::Dense, History::Render, History::Mixed})
    wrong += dependencies(history);
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong != 0;
}
