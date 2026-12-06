// contract: WindowAssociationFlagsTable tracks per-window MakeWindowAssociation flags,
// clears all entries on a null handle, gates Alt+Enter on NO_WINDOW_CHANGES / NO_ALT_ENTER,
// and stays alive via shared_ptr after the owning factory drops its handle.
#include "dxgi_window_association.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kNoWindowChanges = 1u << 0;
constexpr uint32_t kNoAltEnter = 1u << 1;
constexpr uint32_t kNoPrintScreen = 1u << 2;

std::atomic<int> failures{0};

void check(const char *name, bool cond) {
  if (!cond) {
    std::fprintf(stderr, "FAIL %s\n", name);
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

using Table = mullion::WindowAssociationFlagsTable<void *>;

} // namespace

int main() {
  void *const w1 = reinterpret_cast<void *>(0x1001);
  void *const w2 = reinterpret_cast<void *>(0x2002);

  // 1. Default state and per-window flags.
  {
    Table table;
    check("default_zero", table.get(w1) == 0u);
    check("default_allows_alt_enter", Table::allowsAltEnter(table.get(w1), kNoWindowChanges, kNoAltEnter));

    table.set(w1, kNoAltEnter);
    table.set(w2, kNoPrintScreen);
    check("w1_no_alt_enter", table.get(w1) == kNoAltEnter);
    check("w1_blocks_alt_enter", !Table::allowsAltEnter(table.get(w1), kNoWindowChanges, kNoAltEnter));
    check("w2_print_screen_only", table.get(w2) == kNoPrintScreen);
    check("w2_allows_alt_enter", Table::allowsAltEnter(table.get(w2), kNoWindowChanges, kNoAltEnter));

    table.set(w2, kNoWindowChanges);
    check("w2_no_window_changes_blocks", !Table::allowsAltEnter(table.get(w2), kNoWindowChanges, kNoAltEnter));

    // Null handle clears all window associations.
    table.set(nullptr, 0u);
    check("clear_w1", table.get(w1) == 0u);
    check("clear_w2", table.get(w2) == 0u);
    check("clear_restores_alt_enter", Table::allowsAltEnter(table.get(w1), kNoWindowChanges, kNoAltEnter));
  }

  // 2. Shared ownership lifecycle: hook retains flags after factory is destroyed (no ref cycle).
  {
    std::weak_ptr<Table> weak_table;
    std::shared_ptr<Table> hook_ref;
    {
      auto factory_ref = std::make_shared<Table>();
      weak_table = factory_ref;
      hook_ref = factory_ref;
      factory_ref->set(w1, kNoAltEnter);
      check("both_owners_alive", weak_table.use_count() == 2);
    }
    // Factory dropped; hook still safely reads flags.
    check("hook_keeps_table_alive", !weak_table.expired() && weak_table.use_count() == 1);
    check("hook_reads_after_factory_gone", hook_ref->get(w1) == kNoAltEnter);
    hook_ref.reset();
    check("table_freed_when_hook_drops", weak_table.expired());
  }

  // 3. Concurrent reads and writes under sanitizers.
  {
    auto shared = std::make_shared<Table>();
    std::atomic<bool> done{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
      readers.emplace_back([&, i] {
        void *key = (i & 1) ? w1 : w2;
        while (!done.load(std::memory_order_acquire)) {
          uint32_t f = shared->get(key);
          check("valid_flags_bitmask", (f & ~(kNoWindowChanges | kNoAltEnter | kNoPrintScreen)) == 0u);
        }
      });
    }
    for (int iter = 0; iter < 500; ++iter) {
      shared->set(w1, (iter & 1) ? kNoAltEnter : kNoPrintScreen);
      shared->set(w2, (iter & 2) ? kNoWindowChanges : 0u);
      if ((iter % 50) == 0)
        shared->set(nullptr, 0u);
    }
    done.store(true, std::memory_order_release);
    for (auto &t : readers)
      t.join();
  }

  if (failures)
    return 1;
  std::printf("PASS window_association\n");
  return 0;
}
