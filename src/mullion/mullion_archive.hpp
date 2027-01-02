/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include "mullion_shader_cache.hpp"
#include <atomic>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace mullion {

class PipelineArchive {
public:
  // a complete Metal description identifies one binary. a D3D12 PSO can produce several at draw time.
  enum class Match { Exact, Variants };
  struct Key {
    Sha1Digest digest;
    Match match;
  };

  MULLION_API static bool Enabled();
  MULLION_API bool Contains(const Sha1Digest &key);
  static void TrimIdleDevices();
  MULLION_API void TrimIdleArchives();
  bool CanTrim() const { return can_trim_archives_.load(std::memory_order_relaxed); }
  bool HasRoom() const { return archive_places_.load(std::memory_order_relaxed) < kMaxArchiveAdds / 2; }
  bool instrumented() const { return instrumented_; }

  template <typename Info>
  using State = std::conditional_t<std::is_same_v<Info, WMTComputePipelineInfo>, WMT::ComputePipelineState, WMT::RenderPipelineState>;

  template <typename Info>
  MULLION_API WMT::Reference<State<Info>> Create(Info info, WMT::Reference<WMT::Error> &error, Key key);

private:
  friend class Device;
  PipelineArchive(WMT::Device device, uint64_t id);
  ~PipelineArchive();
  WMT::Reference<WMT::Device> device_;
  const uint64_t id_;
  const bool instrumented_;
  uint32_t users_ = 0;

  // a file of the archive, opened by the first lookup that names it
  struct ArchiveShard {
    uint64_t file;
    std::once_flag opened;
    WMT::Reference<WMT::BinaryArchive> archive;
  };
  // the archive is files of this many pipelines, each written once. Metal reads a whole file into the process's own
  // memory when it opens one (macOS 27.3: 395 files of Phantom Blade Zero's, 1.9 GB, took 1.9 GB of it and 2.7 s), and
  // keeps as much again of an archive pipelines are added to, so a file is opened for the pipeline it is recorded to
  // hold, few stay open, and a written one is let go of. Metal's own cache of compiled functions does not stand in for
  // the archive: it drops what it holds past 1 GB, some 8,000 of that game's 52,000 pipelines
  static constexpr uint32_t kPipelinesPerArchive = 32;
  static constexpr size_t kOpenShards = 16, kOpenShardsShort = 4;
  static constexpr uint64_t kOpenShardBytes = 64ull << 20;
  // the pipelines waiting to be added at most. Metal adds them one at a time while a game's precompile makes them on
  // every compile thread (Phantom Blade Zero: 42,700 made and 8,900 added in seven minutes), and each is held with its
  // functions until its turn. one past this is not kept: a later launch makes it again, and keeps it then
  static constexpr uint32_t kMaxArchiveAdds = 1024;
  // the files open for lookups, the last used last (ArchiveShards)
  struct OpenShard {
    std::shared_ptr<ArchiveShard> shard;
    uint64_t bytes;
  };
  mullion::mutex open_shards_lock_;
  std::list<OpenShard> open_shards_;
  uint64_t open_bytes_ = 0, open_limit_ = 0;
  std::atomic<bool> can_trim_archives_{false};
  // the archive's files found when it was opened and those written since, without those Metal could not read. the store
  // can name others: deleted ones, and ones another process has written since. under open_shards_lock_
  std::unordered_map<uint64_t, uint64_t> archive_files_;
  std::string archive_path_;
  mullion::mutex archive_mutex_;
  mullion::condition_variable archive_changed_;
  // an exact key stays claimed until the shader store publishes its file or the write fails
  std::unordered_set<Sha1Digest> pending_;
  std::deque<std::pair<WMT::Reference<WMT::Object>, Key>> archive_adds_;
  std::atomic<uint32_t> archive_places_{0};
  std::atomic<uint64_t> publications_{0};
  bool archive_closing_ = false;
  mullion::thread archive_writer_;

  std::string ShardPath(uint64_t file);
  void TrimOpenShards(std::list<OpenShard> &closed, bool pressure);
  std::vector<std::shared_ptr<ArchiveShard>> ArchiveShards(const ShaderCache::ArchiveFiles &files);
  bool TakeArchivePlace(const Key &key, const ShaderCache::ArchiveFiles &files, uint64_t publications);
  void LeaveArchivePlace(const Key &key);
  void ArchivePipeline(WMT::Object pipeline, const Key &key);
  void WriteArchive();
};

} // namespace mullion
