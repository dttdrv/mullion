#pragma once

#include "airconv_public.h"
#include "sha1/sha1_util.hpp"
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace mullion {

// Estimates the parsed SM50ShaderInternal memory held for a shader container by inspecting only its code chunk
// (DXIL or SHEX/SHDR), ignoring application PRIV/STAT/RDEF chunks that SM50Initialize does not retain.
// DXBC expands tokenized instructions into BasicBlock/Instruction trees (~16x raw SHEX bytes); DXIL keeps the bitcode
// string (~1x raw DXIL bytes).
inline size_t
ShaderParseEstimatedBytes(const void *bytecode, size_t length) {
  if (!bytecode || length < 32)
    return length;
  const auto *bytes = static_cast<const uint8_t *>(bytecode);
  if (std::memcmp(bytes, "DXBC", 4) != 0)
    return length;
  auto read_u32 = [&](size_t at) {
    uint32_t v = 0;
    std::memcpy(&v, bytes + at, sizeof(v));
    return v;
  };
  uint32_t declared = read_u32(24);
  uint32_t count = read_u32(28);
  size_t limit = declared <= length ? declared : length;
  if (count > 64 || 32 + size_t(count) * 4 > limit)
    return length;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t off = read_u32(32 + size_t(i) * 4);
    if (off + 8 > limit)
      continue;
    uint32_t chunk_size = read_u32(off + 4);
    if (off + 8 + size_t(chunk_size) > limit)
      continue;
    if (std::memcmp(bytes + off, "DXIL", 4) == 0)
      return chunk_size;
    if (std::memcmp(bytes + off, "SHEX", 4) == 0 || std::memcmp(bytes + off, "SHDR", 4) == 0)
      return size_t(chunk_size) * 16;
  }
  return length;
}

// Bounded LRU of recently initialized SM50 shader conversion states owned by a device. Keeping a reference here lets
// airconv's initialized_by_bytecode (0a878363) share one parse across sequential pipelines created during loading,
// while evicting older idle parses once the byte budget is reached instead of pinning every shader's IR for the entire
// lifetime of every live ID3D12PipelineState.
class ShaderParseCache {
  struct Entry {
    Sha1Digest key;
    size_t bytes;
    sm50_shader_t shader;
  };

  static bool
  DefaultEnabled() {
    auto skip = std::getenv("MULLION_AIRCONV_SKIP");
    if (!skip)
      skip = std::getenv("DXMT_AIRCONV_SKIP");
    return !skip || !std::strstr(skip, "init-cache");
  }

  std::mutex mutex_;
  std::list<Entry> lru_;
  std::unordered_map<Sha1Digest, std::list<Entry>::iterator> by_key_;
  size_t max_bytes_;
  size_t bytes_ = 0;
  bool enabled_;

public:
  static constexpr size_t kDefaultMaxBytes = 8ull << 20;

  explicit ShaderParseCache(size_t max_bytes = kDefaultMaxBytes) :
      max_bytes_(max_bytes),
      enabled_(max_bytes > 0 && DefaultEnabled()) {}

  ShaderParseCache(const ShaderParseCache &) = delete;
  ShaderParseCache &operator=(const ShaderParseCache &) = delete;

  ~ShaderParseCache() {
    Clear();
  }

  // Takes ownership of `shader` (which the caller obtained from SM50Initialize). Evicted or duplicate handles are
  // destroyed outside mutex_.
  void
  Retain(const Sha1Digest &key, size_t estimated_bytes, sm50_shader_t shader) {
    if (!shader)
      return;
    if (!enabled_ || estimated_bytes > max_bytes_) {
      SM50Destroy(shader);
      return;
    }
    std::vector<sm50_shader_t> to_destroy;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (auto it = by_key_.find(key); it != by_key_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        to_destroy.push_back(shader);
      } else {
        size_t cost = estimated_bytes ? estimated_bytes : 1;
        lru_.push_front(Entry{key, cost, shader});
        by_key_.emplace(key, lru_.begin());
        bytes_ += cost;
        while (bytes_ > max_bytes_ && !lru_.empty()) {
          auto &oldest = lru_.back();
          bytes_ -= oldest.bytes;
          by_key_.erase(oldest.key);
          to_destroy.push_back(oldest.shader);
          lru_.pop_back();
        }
      }
    }
    for (auto s : to_destroy)
      SM50Destroy(s);
  }

  void
  Clear() {
    std::vector<sm50_shader_t> to_destroy;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      to_destroy.reserve(lru_.size());
      for (auto &e : lru_)
        to_destroy.push_back(e.shader);
      lru_.clear();
      by_key_.clear();
      bytes_ = 0;
    }
    for (auto s : to_destroy)
      SM50Destroy(s);
  }

  size_t
  Bytes() {
    std::lock_guard<std::mutex> lock(mutex_);
    return bytes_;
  }

  size_t
  Count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return lru_.size();
  }
};

} // namespace mullion
