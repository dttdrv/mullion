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

#include "mullion_archive.hpp"
#include "mullion_device.hpp"
#include "mullion_memory.hpp"
#include "mullion_info.hpp"
#include "util_env.hpp"
#include "util_error.hpp"
#include "util_string.hpp"
#include <algorithm>
#include <array>
#include <chrono>

namespace mullion {

namespace {
mullion::mutex registry_lock;
std::unordered_map<uint64_t, PipelineArchive *> archives;
} // namespace

// the program's archive is beside its shader cache, but not in a process that may be captured: Metal captures no
// mesh pipeline made with a binary archive ("Capturing Mesh Shaders with Binary Archives is not supported")
bool
PipelineArchive::Enabled() {
  return !ShaderCacheDirectory().empty() && env::getEnvVar("MTL_CAPTURE_ENABLED") != "1";
}

PipelineArchive *
Device::archive() {
  std::call_once(archive_opened_, [this] {
    if (!PipelineArchive::Enabled())
      return;
    auto &cache = ShaderCache::getInstance();
    if (!cache.getReader() && !cache.getWriter())
      return;
    auto id = device_.registryID();
    std::lock_guard lock(registry_lock);
    auto &archive = archives[id];
    if (!archive)
      archive = new PipelineArchive(device_, id);
    ++archive->users_;
    archive_.store(archive, std::memory_order_release);
  });
  return readyArchive();
}

Device::~Device() {
  auto *archive = readyArchive();
  if (!archive || this_thread::isInModuleDetachment())
    return;
  // the next opener must see the files written by the last user. the writer never takes registry_lock.
  std::lock_guard lock(registry_lock);
  if (!--archive->users_) {
    archives.erase(archive->id_);
    delete archive;
  }
}

PipelineArchive::PipelineArchive(WMT::Device device, uint64_t id) :
    device_(device), id_(id), instrumented_(ShaderValidationEnabled()) {
  // runtimes can share the folder: a converter version finds none of the pipelines another one archived, so the files
  // of older ones go, as the shader store's do (CacheWriter_alloc_init), and those of newer ones are left. the digit
  // after the converter's version is the files' own: 1 since the store records which file holds a pipeline, which it
  // did not of those before
  auto pipelines = ShaderCacheDirectory() + str::format("pipelines_", ShaderMetalVersion(), "_");
  archive_path_ = str::format(pipelines, "v", kMullionShaderCacheVersion, "1_");
  WMT::Reference<WMT::DispatchData> found(WMTRemoveOtherVersions(pipelines.c_str(), archive_path_.c_str()));
  std::vector<WMTArchiveFile> files(found.getBytes(nullptr, 0) / sizeof(WMTArchiveFile));
  found.getBytes(files.data(), files.size() * sizeof(WMTArchiveFile));
  for (auto [file, bytes] : files)
    archive_files_.emplace(file, bytes);
  open_limit_ = std::min(kOpenShardBytes, memory::Limit(device_) / 128);
}

PipelineArchive::~PipelineArchive() {
  if (archive_writer_.joinable()) {
    {
      std::lock_guard lock(archive_mutex_);
      archive_closing_ = true;
    }
    archive_changed_.notify_one();
    archive_writer_.join();
  }
}

std::string
PipelineArchive::ShardPath(uint64_t file) {
  return str::format(archive_path_, file, ".metallib");
}

// a name no other write gives, in this process or another one sharing the folder: the second it is written in, the
// process's id, and a count of the process's writes. the time alone repeats across processes (GetSystemTimeAsFileTime
// moves in steps coarser than its 100 ns), and the process id alone repeats across launches. a process writes far
// fewer than 4096 files a second (a device writes one a burst, half a second apart at most), so the count does not
// come round within one second
static uint64_t
ArchiveFileName() {
  static std::atomic<uint32_t> written{0};
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  const uint64_t seconds = (uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime) / 10000000;
  // Wine's process ids are multiples of 4 and stay far below 2^22
  const uint64_t process = (GetCurrentProcessId() >> 2) & 0xFFFFF;
  return (seconds & 0xFFFFFFFF) << 32 | process << 12 | (written.fetch_add(1, std::memory_order_relaxed) & 0xFFF);
}

// under open_shards_lock_. release what no lookup uses any more after the lock
void
PipelineArchive::TrimOpenShards(std::list<OpenShard> &closed, bool pressure) {
  auto keep = pressure ? kOpenShardsShort : kOpenShards;
  while (open_shards_.size() > keep && (pressure || open_bytes_ > open_limit_)) {
    open_bytes_ -= open_shards_.front().bytes;
    closed.splice(closed.end(), open_shards_, open_shards_.begin());
  }
  can_trim_archives_.store(open_shards_.size() > kOpenShardsShort, std::memory_order_relaxed);
}

// pressure can arrive long after the last pipeline lookup
void
PipelineArchive::TrimIdleDevices() {
  // the last user can be waiting on Metal. try again at the next heartbeat instead of holding it up.
  std::unique_lock lock(registry_lock, std::try_to_lock);
  if (!lock)
    return;
  for (auto &[id, archive] : archives)
    if (archive && archive->CanTrim())
      archive->TrimIdleArchives();
}

void
PipelineArchive::TrimIdleArchives() {
  std::list<OpenShard> closed;
  std::lock_guard lock(open_shards_lock_);
  TrimOpenShards(closed, true);
}

std::vector<std::shared_ptr<PipelineArchive::ArchiveShard>>
PipelineArchive::ArchiveShards(const ShaderCache::ArchiveFiles &files) {
  std::vector<std::shared_ptr<ArchiveShard>> shards;
  std::list<OpenShard> closed;
  for (auto file : files) {
    std::shared_ptr<ArchiveShard> shard;
    {
      std::lock_guard lock(open_shards_lock_);
      auto found = std::ranges::find(open_shards_, file, [](auto &open) { return open.shard->file; });
      if (found != open_shards_.end()) {
        open_shards_.splice(open_shards_.end(), open_shards_, found);
      } else {
        // only small files of known size earn more places. a missing or newly written file takes the whole allowance
        auto entry = archive_files_.find(file);
        auto bytes = entry != archive_files_.end() && entry->second
                         ? std::clamp(entry->second, memory::kPoolMinBytes, kOpenShardBytes)
                         : kOpenShardBytes;
        open_shards_.push_back({std::make_shared<ArchiveShard>(file), bytes});
        open_bytes_ += bytes;
      }
      shard = open_shards_.back().shard;
      TrimOpenShards(closed, memory::Governing());
    }
    std::call_once(shard->opened, [&] {
      WMT::Reference<WMT::Error> error;
      auto path = ShardPath(file);
      shard->archive = device_.newBinaryArchive(path.c_str(), error);
      if (shard->archive)
        return;
      WARN("the pipeline archive ", path, " cannot be read: ", error.description().getUTF8String());
      std::lock_guard lock(open_shards_lock_);
      archive_files_.erase(file);
    });
    if (shard->archive)
      shards.push_back(std::move(shard));
  }
  return shards;
}

bool
PipelineArchive::Contains(const Sha1Digest &key) {
  auto files = ShaderCache::getInstance().archivedIn(key);
  if (files.empty())
    return false;
  std::lock_guard lock(open_shards_lock_);
  return std::ranges::any_of(files, [&](uint64_t file) { return archive_files_.contains(file); });
}

bool
PipelineArchive::TakeArchivePlace(const Key &key, const ShaderCache::ArchiveFiles &files, uint64_t publications) {
  if (!ShaderCache::getInstance().getWriter())
    return false;
  std::lock_guard lock(archive_mutex_);
  if (archive_closing_ || archive_places_.load(std::memory_order_relaxed) >= kMaxArchiveAdds)
    return false;
  if (key.match == Match::Exact) {
    // another device may have finished writing between this lookup and the reservation
    if (publications != publications_.load(std::memory_order_relaxed) &&
        !std::ranges::equal(files, ShaderCache::getInstance().archivedIn(key.digest)))
      return false;
    if (!pending_.insert(key.digest).second)
      return false;
  }
  archive_places_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void
PipelineArchive::LeaveArchivePlace(const Key &key) {
  if (key.match == Match::Exact)
    pending_.erase(key.digest);
  archive_places_.fetch_sub(1, std::memory_order_relaxed);
}

void
PipelineArchive::ArchivePipeline(WMT::Object pipeline, const Key &key) {
  std::unique_lock lock(archive_mutex_);
  if (!archive_closing_ && !archive_writer_.joinable()) {
    try {
      archive_writer_ = mullion::thread([this] { WriteArchive(); });
    } catch (const MTLD3DError &error) {
      WARN("pipeline archive writes disabled: ", error.what());
      archive_closing_ = true;
    }
  }
  if (!archive_closing_) {
    try {
      archive_adds_.emplace_back(pipeline, key);
      lock.unlock();
      archive_changed_.notify_one();
      return;
    } catch (const std::bad_alloc &) {
      // a later compile can retry the add
    }
  }
  LeaveArchivePlace(key);
  lock.unlock();
  WMT::BinaryArchive{}.add(pipeline);
}

template <typename Info>
WMT::Reference<PipelineArchive::State<Info>>
PipelineArchive::Create(Info info, WMT::Reference<WMT::Error> &error, Key key) {
  auto make = [&] {
    if constexpr (std::is_same_v<Info, WMTComputePipelineInfo>)
      return device_.newComputePipelineState(info, error);
    else
      return device_.newRenderPipelineState(info, error);
  };
  auto publications = publications_.load(std::memory_order_acquire);
  auto files = ShaderCache::getInstance().archivedIn(key.digest);
  auto shards = ArchiveShards(files);
  if (!shards.empty()) {
    std::vector<obj_handle_t> archives;
    for (auto &shard : shards)
      archives.push_back(shard->archive.handle);
    info.binary_archives_for_lookup.set(archives.data());
    info.num_binary_archives_for_lookup = archives.size();
    info.fail_on_binary_archive_miss = true;
    if (auto found = make())
      return found;
  }
  // Compiling the miss with the same archives can make Metal release a binary entry twice at teardown.
  info.fail_on_binary_archive_miss = false;
  info.num_binary_archives_for_lookup = 0;
  info.binary_archives_for_lookup.set(nullptr);
  // not kept when as many wait for the archive's thread as may
  auto limit = key.match == Match::Exact ? 1u : ShaderCache::kMaxArchivedIn;
  info.keep_for_binary_archive = shards.size() < limit && TakeArchivePlace(key, files, publications);
  error = {};
  if (!info.keep_for_binary_archive)
    return make();
  try {
    auto made = make();
    if (made)
      ArchivePipeline(made, key);
    else {
      std::lock_guard lock(archive_mutex_);
      LeaveArchivePlace(key);
    }
    return made;
  } catch (...) {
    std::lock_guard lock(archive_mutex_);
    LeaveArchivePlace(key);
    throw;
  }
}

template WMT::Reference<PipelineArchive::State<WMTRenderPipelineInfo>>
PipelineArchive::Create(WMTRenderPipelineInfo, WMT::Reference<WMT::Error> &, Key);
template WMT::Reference<PipelineArchive::State<WMTMeshRenderPipelineInfo>>
PipelineArchive::Create(WMTMeshRenderPipelineInfo, WMT::Reference<WMT::Error> &, Key);
template WMT::Reference<PipelineArchive::State<WMTComputePipelineInfo>>
PipelineArchive::Create(WMTComputePipelineInfo, WMT::Reference<WMT::Error> &, Key);

// adds the pipelines to an archive, one at a time, and writes it to a file of its own once additions stop for as long
// as the last write took, or once it is full: a burst of new pipelines is written once. Metal fails to write an
// archive again once it holds a pipeline whose vertex function it held before (macOS 27.3: "expecting 'fragment'
// stage in pipeline no. '1'"), so each write starts another. nothing looks a pipeline up in it before it is written:
// Metal's own cache still has what this launch just compiled. the device's end adds and writes what is left
void
PipelineArchive::WriteArchive() {
  env::setThreadName("mullion-archive-thread");
  std::unique_lock lock(archive_mutex_);
  std::chrono::steady_clock::duration took{};
  WMT::Reference<WMT::BinaryArchive> adding;
  // the pipeline keys of those in `adding`, recorded once it is written
  small_vector<Key, kPipelinesPerArchive> keys;
  // Metal's packing helper cannot write to every disk, and where it fails once it fails for each archive
  bool refused = false;
  for (;;) {
    archive_changed_.wait(lock, [&] { return archive_closing_ || !archive_adds_.empty(); });
    while (!archive_adds_.empty() && keys.size() < kPipelinesPerArchive) {
      auto [pipeline, key] = std::move(archive_adds_.front());
      archive_adds_.pop_front();
      lock.unlock();
      WMT::Reference<WMT::Error> error;
      if (!adding && !refused) {
        adding = device_.newBinaryArchive(nullptr, error);
        if (!adding) {
          WARN("cannot create a pipeline archive: ", error.description().getUTF8String());
          refused = true;
        }
      }
      // a null archive discards the descriptor retained before the write failed
      bool added = adding.add(pipeline);
      pipeline = nullptr;
      lock.lock();
      if (refused)
        archive_closing_ = true;
      if (added)
        keys.push_back(key);
      else
        LeaveArchivePlace(key);
    }
    // a burst's pipelines go in one file, as long as they keep coming within the last write's time, and half a second
    // before the first write, which has none to go by
    auto idle = std::max<std::chrono::steady_clock::duration>(took, std::chrono::milliseconds(500));
    if (keys.empty()) {
      if (archive_closing_)
        return;
      continue;
    }
    if (keys.size() < kPipelinesPerArchive && !archive_closing_ &&
        archive_changed_.wait_for(lock, idle, [&] { return archive_closing_ || !archive_adds_.empty(); }))
      continue;
    bool last = archive_closing_ && archive_adds_.empty();
    lock.unlock();
    auto start = std::chrono::steady_clock::now();
    if (adding) {
      uint64_t file = ArchiveFileName();
      auto path = ShardPath(file);
      WMT::Reference<WMT::Error> error;
      if (!adding.serialize(path.c_str(), error)) {
        // Metal faulted writing it and holds its queue from then on, so its release would wait for good: it is left as
        // it is, with the pipelines it held, which the next launch compiles again
        ERR("Metal faulted writing the pipeline archive ", path, "; its ", keys.size(), " pipelines are not kept");
        adding.handle = NULL_OBJECT_HANDLE;
        refused = true;
      } else if (error) {
        ERR("Failed to write the pipeline archive ", path, ": ", error.description().getUTF8String());
        refused = true;
      } else {
        {
          std::lock_guard lock(open_shards_lock_);
          archive_files_.emplace(file, 0);
        }
        std::array<Sha1Digest, kPipelinesPerArchive> indexed;
        std::ranges::transform(keys, indexed.begin(), &Key::digest);
        ShaderCache::getInstance().setArchived(std::span(indexed).first(keys.size()), file);
        publications_.fetch_add(1, std::memory_order_release);
      }
      adding = nullptr;
    }
    took = std::chrono::steady_clock::now() - start;
    lock.lock();
    if (refused)
      archive_closing_ = true;
    for (auto &key : keys)
      LeaveArchivePlace(key);
    keys.clear();
    if (last)
      return;
  }
}

} // namespace mullion
