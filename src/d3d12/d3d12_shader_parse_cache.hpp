#pragma once

#include "airconv_public.h"
#include "sha1/sha1_util.hpp"
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <list>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>
#include <utility>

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
  const size_t declared = read_u32(24);
  const size_t count = read_u32(28);
  const size_t table = 32;
  if (declared > length || declared < table || count > (declared - table) / sizeof(uint32_t))
    return length;
  const size_t first_chunk = table + count * sizeof(uint32_t);
  // SM50Initialize takes the first DXIL, then the first SHEX or SHDR in that order of preference.
  std::optional<size_t> shex, shdr;
  for (size_t i = 0; i < count; i++) {
    const size_t off = read_u32(table + i * sizeof(uint32_t));
    if (off < first_chunk || off > declared - 8)
      return length;
    const size_t chunk_size = read_u32(off + 4);
    if (chunk_size > declared - off - 8)
      return length;
    if (std::memcmp(bytes + off, "DXIL", 4) == 0)
      return chunk_size;
    if (!shex && std::memcmp(bytes + off, "SHEX", 4) == 0)
      shex = chunk_size;
    if (!shdr && std::memcmp(bytes + off, "SHDR", 4) == 0)
      shdr = chunk_size;
  }
  const size_t code = shex.value_or(shdr.value_or(0));
  if (!code)
    return length;
  return code > SIZE_MAX / 16 ? SIZE_MAX : code * 16;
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

    Entry(const Sha1Digest &key, size_t bytes, sm50_shader_t shader) : key(key), bytes(bytes), shader(shader) {}
    Entry(Entry &&other) noexcept :
        key(other.key), bytes(other.bytes), shader(std::exchange(other.shader, nullptr)) {}
    ~Entry() {
      if (shader)
        SM50Destroy(shader);
    }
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

  // called as pipeline compilation ends, including from destructors
  void
  Retain(const Sha1Digest &key, size_t estimated_bytes, sm50_shader_t shader) {
    Entry incoming(key, estimated_bytes ? estimated_bytes : 1, shader);
    if (!shader || !enabled_ || incoming.bytes > max_bytes_)
      return;
    // duplicate and evicted references go to airconv after the lock
    try {
      std::list<Entry> retired;
      std::lock_guard<std::mutex> lock(mutex_);
      if (auto it = by_key_.find(key); it != by_key_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        return;
      }
      // splice preserves the iterator. publish neither the node nor its cost if indexing fails
      retired.emplace_front(std::move(incoming));
      by_key_.emplace(key, retired.begin());
      lru_.splice(lru_.begin(), retired, retired.begin());
      bytes_ += lru_.front().bytes;
      while (bytes_ > max_bytes_) {
        auto oldest = std::prev(lru_.end());
        bytes_ -= oldest->bytes;
        by_key_.erase(oldest->key);
        retired.splice(retired.end(), lru_, oldest);
      }
    } catch (const std::bad_alloc &) {
      // a cache miss under memory pressure leaves the existing entries intact
      return;
    }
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
