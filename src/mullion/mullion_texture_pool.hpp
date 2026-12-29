#pragma once
#include "mullion_heartbeat.hpp"
#include "mullion_texture.hpp"
#include "thread.hpp"
#include <functional>
#include <list>

namespace mullion {

// textures released lately, with their memory resident: a texture of the same Metal description made next takes one
// instead of new memory, which the kernel wires and zeroes at the first submission naming it (5.1 ms a frame for four
// 4096x4096 RGBA8 targets on an M6, d3d11_perf_probe big_targets). it holds at most memory::TexturePoolLimit, for
// memory::kTexturePoolAge, left out of QueryVideoMemoryInfo's usage
class TexturePool final : public TextureRecycler {
public:
  // `count` takes each change of the bytes held, `let_go` ends what the API keeps of a texture the pool frees
  TexturePool(
      WMT::Device device, std::function<void(int64_t)> count, std::function<void(TextureAllocation &)> let_go
  ) :
      device_(device), count_(std::move(count)), let_go_(std::move(let_go)) {}
  // describes a new allocation for the pool, where it is large enough: the kernel wires a small one quickly, and Metal
  // suballocates it where the device's count shows nothing
  static bool describe(TextureAllocation &allocation, const WMTTextureInfo &info);
  // keeps a described allocation, with a reference of its own. false where it does not
  bool recycle(TextureAllocation *allocation) override;
  // the latest given back of this description, or none
  Rc<TextureAllocation> take(const WMTTextureInfo &info);
  // frees what was kept long enough: a cheap check, made with each frame or submission
  void age();
  // frees everything. false where there was nothing
  bool drain() { return release(UINT64_MAX); }
  // the device goes: nothing more is kept
  void close();
  // the working set counts pooled textures too: what runs out of memory is made again without them
  template <typename Make>
  HRESULT
  retryWithoutPool(Make &&make) {
    auto attempt = [&]() -> HRESULT {
      try {
        return make();
      } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
      }
    };
    HRESULT hr = attempt();
    if (hr != E_OUTOFMEMORY)
      return hr;
    // pressure may already have emptied the pool while Metal still holds its removals
    const bool drained = drain();
    if (!heartbeat::CommitRemovals() && !drained)
      return hr;
    return attempt();
  }

private:
  struct Entry {
    Rc<TextureAllocation> allocation;
    uint64_t at;
    Entry(TextureAllocation *allocation, uint64_t at) : allocation(allocation), at(at) {}
  };
  // counts the bytes entries_ has now, under the lock
  void holds(uint64_t bytes);
  bool release(uint64_t before);
  void letGo(std::list<Entry> &freed);

  WMT::Device device_;
  std::function<void(int64_t)> count_;
  std::function<void(TextureAllocation &)> let_go_;
  mullion::mutex mutex_;
  // the oldest first. a list, as moving entries out of it to free them allocates nothing
  std::list<Entry> entries_;
  uint64_t bytes_ = 0;
  uint64_t limit_ = 0;
  bool closed_ = false;
  std::atomic<uint64_t> oldest_ = 0; // when it was given back, 0 for none
};

} // namespace mullion
