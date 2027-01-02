#include "d3d12_pipeline.hpp"
#include "d3d12_device.hpp"
#include "mullion_compile.hpp"
#include "mullion_memory.hpp"
#include "mullion_qos.hpp"
#include "mullion_shader_cache.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <optional>
#include <unordered_map>
#include <unordered_set>

// every pipeline a program creates is written to its shader cache with everything it is
// made of (its description, shaders and root signature), and the first device of a later run fills archive gaps on
// background threads as it starts, which leaves their converted functions in the cache and their Metal pipelines in
// the pipeline archive: a pipeline the program creates during play is then made from those, not compiled. The
// records live in the cache's table, so they go with its AIRCONV_VERSION. Fossilize's replay, for Metal.
// it is for the launches after this one and yields to this one: a pipeline the archive holds is left out, the others
// wait while the application compiles its own (Metal has one compiler service: Phantom Blade Zero's first frame of play
// took 17 s beside 3 threads of replay) and for the archive's thread to keep up, and none is made once macOS is short
// of memory. what is left is made by a later launch
namespace mullion::replay {

// the recorded pipelines of a store, made again by the threads of one device after another (Run)
struct Replay {
  WMT::Reference<WMT::CacheReader> reader;
  std::vector<Sha1Digest> keys;
  std::atomic<size_t> next = 0, made = 0, marked = 0, failed = 0;
  std::atomic<int> running = 0;
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

// the replay's threads on one device (MTLD3D12Device::replay_threads), shared by the device and each thread
struct Threads {
  std::atomic<uint32_t> count = 0;
  mullion::mutex mutex;
  // those still running, and the priority they run at: a release that waits for them raises it to its own, at most
  // THREAD_PRIORITY_HIGHEST
  std::vector<HANDLE> handles;
  int priority = THREAD_PRIORITY_LOWEST;
};

struct Recorder {
  WMT::CacheWriter writer;
  mullion::mutex mutex;
  std::unordered_set<Sha1Digest> keys;
  std::unordered_set<Sha1Digest> blobs;
  uint32_t sampler_emulations = 0;
  uint32_t part = 0;
  std::vector<Sha1Digest> current;
  std::shared_ptr<Replay> replay;
};

namespace {

thread_local bool replaying = false;

// a record holds descriptions as they are in memory, pointers and all: a 32-bit program's are its own
constexpr bool k32Bit = sizeof(void *) == 4;
constexpr auto &kRecordMagic = k32Bit ? "REPLAYP4" : "REPLAYPS";
constexpr auto &kListMagic = k32Bit ? "REPLAYL4" : "REPLAYLS";
constexpr char kBlobMagic[] = "REPLAYBL";
constexpr char kSamplersMagic[] = "SAMPLERS";
constexpr uint32_t kFormatLegacy = 1;
constexpr uint32_t kFormat = 2;
constexpr uint32_t kFormatViews = 3;
// a list part holds this many keys: each new pipeline writes the part it lands in again, not the whole list
constexpr uint32_t kPart = 256;

Sha1Digest
RecordKey(const Sha1Digest &pipeline) {
  Sha1HashState h;
  h.update(kRecordMagic, sizeof(kRecordMagic));
  h.update(pipeline);
  return h.final();
}

Sha1Digest
PartKey(uint32_t part) {
  Sha1HashState h;
  h.update(kListMagic, sizeof(kListMagic));
  h.update(part);
  return h.final();
}

Sha1Digest
BlobKey(const Sha1Digest &content) {
  Sha1HashState h;
  h.update(kBlobMagic, sizeof(kBlobMagic));
  h.update(content);
  return h.final();
}

Sha1Digest
SamplersKey() {
  return Sha1HashState::compute(kSamplersMagic, sizeof(kSamplersMagic));
}

struct Writer {
  std::string bytes;
  template <typename T>
  void
  put(const T &value) {
    bytes.append(reinterpret_cast<const char *>(&value), sizeof(T));
  }
  void
  blob(const void *data, size_t size) {
    put(uint64_t(data ? size : 0));
    if (data && size)
      bytes.append(reinterpret_cast<const char *>(data), size);
  }
  void
  text(const char *s) {
    blob(s, s ? strlen(s) + 1 : 0);
  }
};

struct Reader {
  const char *at, *end;
  bool ok = true;
  template <typename T>
  T
  get() {
    T value{};
    if (size_t(end - at) < sizeof(T)) {
      ok = false;
      return value;
    }
    memcpy(&value, at, sizeof(T));
    at += sizeof(T);
    return value;
  }
  const char *
  blob(size_t *size) {
    auto length = get<uint64_t>();
    if (!ok || uint64_t(end - at) < length) {
      ok = false;
      return nullptr;
    }
    *size = length;
    if (!length)
      return nullptr;
    auto data = at;
    at += length;
    return data;
  }
  const char *
  text() {
    size_t size;
    auto name = blob(&size);
    if (name && name[size - 1])
      ok = false;
    return name;
  }
};

// stores a deduplicated blob under REPLAYBL(sha1(data)) before any pipeline record that references it.
// holding recorder.mutex across writer.set guarantees FIFO write ordering on CacheWriter's serial queue
// even when concurrent threads record pipelines sharing the same shader.
void
StoreBlob(Writer &w, Recorder &recorder, WMT::CacheWriter &writer, const void *data, size_t size,
          const Sha1Digest *exact = nullptr) {
  w.put(uint8_t(data && size));
  if (!data || !size)
    return;
  auto digest = exact ? *exact : Sha1HashState::compute(data, size);
  w.put(digest);
  std::lock_guard lock(recorder.mutex);
  if (recorder.blobs.insert(digest).second)
    writer.set(BlobKey(digest), WMT::MakeDispatchData(const_cast<void *>(data), size));
}

// one input per slot and worker. loading later stages must not move earlier ones
struct ReplayInput {
  std::optional<Sha1Digest> digest;
  std::string bytes;
};

struct ReplayInputs {
  std::deque<ReplayInput> slots;
  std::optional<Sha1Digest> signature_digest;
  Com<ID3D12RootSignature> signature;
};

// getBytes copies a whole record or returns its required size without writing.
bool
Read(WMT::DispatchData data, std::string &bytes) {
  if (!data)
    return false;
  auto size = data.getBytes(bytes.data(), bytes.size());
  if (!size || size > bytes.max_size())
    return false;
  bool copied = size <= bytes.size();
  bytes.resize(size);
  return copied || data.getBytes(bytes.data(), size) == size;
}

bool
LoadBlob(
    Reader &r, uint32_t format, WMT::CacheReader &reader, ReplayInput &last, const void **out_data, SIZE_T *out_size
) {
  *out_data = nullptr;
  *out_size = 0;
  if (format == kFormatLegacy) {
    size_t size = 0;
    auto data = r.blob(&size);
    *out_size = size;
    if (data) {
      last.digest.reset();
      last.bytes.assign(data, *out_size);
      *out_data = last.bytes.data();
    }
    return r.ok;
  }
  uint8_t present = r.get<uint8_t>();
  if (!r.ok || present > 1)
    return false;
  if (!present)
    return true;
  auto digest = r.get<Sha1Digest>();
  if (!r.ok)
    return false;
  if (last.digest != digest) {
    last.digest.reset();
    if (!Read(reader.get(BlobKey(digest)), last.bytes) ||
        Sha1HashState::compute(last.bytes.data(), last.bytes.size()) != digest)
      return false;
    last.digest = digest;
  }
  *out_data = last.bytes.data();
  *out_size = last.bytes.size();
  return true;
}

std::string
Serialize(const PipelineStateStream &stream, std::initializer_list<const PipelineShader *> stages, Recorder &recorder,
          WMT::CacheWriter &writer) {
  Writer w;
  const auto &views = stream.views;
  w.put(views.ViewInstanceCount ? kFormatViews : kFormat);
  bool compute = stream.desc_cs.CS.pShaderBytecode;
  w.put(uint8_t(compute));
  // a signature the shaders embed is theirs to give again
  auto signature = compute ? stream.desc_cs.pRootSignature : stream.desc_graphics.pRootSignature;
  const void *blob = nullptr;
  UINT blob_size = signature ? static_cast<MTLD3D12RootSignature *>(signature)->GetBlob(&blob) : 0;
  StoreBlob(w, recorder, writer, blob, blob_size);
  auto &g = stream.desc_graphics;
  if (compute) {
    auto desc = stream.desc_cs;
    desc.pRootSignature = nullptr;
    desc.CS = {};
    desc.CachedPSO = {};
    w.put(desc);
  } else {
    auto desc = g;
    desc.pRootSignature = nullptr;
    desc.VS = desc.PS = desc.DS = desc.HS = desc.GS = {};
    desc.StreamOutput.pSODeclaration = nullptr;
    desc.StreamOutput.pBufferStrides = nullptr;
    desc.InputLayout.pInputElementDescs = nullptr;
    desc.CachedPSO = {};
    w.put(desc);
  }
  // replay restores the checked containers, including debug parts
  for (auto stage : stages)
    StoreBlob(w, recorder, writer, stage->code.pShaderBytecode, stage->code.BytecodeLength, &stage->exact);
  if (compute)
    return std::move(w.bytes);
  for (UINT i = 0; i < g.StreamOutput.NumEntries; i++) {
    auto entry = g.StreamOutput.pSODeclaration[i];
    w.text(entry.SemanticName);
    entry.SemanticName = nullptr;
    w.put(entry);
  }
  w.blob(g.StreamOutput.pBufferStrides, g.StreamOutput.NumStrides * sizeof(UINT));
  for (UINT i = 0; i < g.InputLayout.NumElements; i++) {
    auto element = g.InputLayout.pInputElementDescs[i];
    w.text(element.SemanticName);
    element.SemanticName = nullptr;
    w.put(element);
  }
  w.put(uint8_t(stream.depth_bounds));
  w.put(uint8_t(stream.depth_stencil2.has_value()));
  if (stream.depth_stencil2)
    w.put(*stream.depth_stencil2);
  if (views.ViewInstanceCount) {
    w.put(views.ViewInstanceCount);
    w.put(views.Flags);
    for (UINT i = 0; i < views.ViewInstanceCount; i++)
      w.put(views.pViewInstanceLocations[i]);
  }
  return std::move(w.bytes);
}

// a recorded pipeline, made again: false when the record is not whole or not of this build's format
bool
Make(MTLD3D12Device *device, const Sha1Digest &key, WMT::CacheReader &reader, ReplayInputs &last, std::string &bytes) {
  if (!Read(reader.get(RecordKey(key)), bytes) || bytes.size() <= sizeof(Sha1Digest))
    return false;
  const auto body = bytes.size() - sizeof(Sha1Digest);
  if (memcmp(Sha1HashState::compute(bytes.data(), body).data, bytes.data() + body, sizeof(Sha1Digest)))
    return false;
  Reader r{bytes.data(), bytes.data() + body};
  uint32_t format = r.get<uint32_t>();
  auto compute = r.get<uint8_t>();
  if (!r.ok || (format != kFormat && format != kFormatLegacy && format != kFormatViews) ||
      compute > 1 || (compute && format == kFormatViews))
    return false;
  size_t slot = 0;
  auto load = [&](const void **data, SIZE_T *size) {
    if (slot == last.slots.size())
      last.slots.emplace_back();
    return LoadBlob(r, format, reader, last.slots[slot++], data, size);
  };
  const void *signature_blob = nullptr;
  SIZE_T signature_size = 0;
  if (!load(&signature_blob, &signature_size))
    return false;
  auto &digest = last.slots.front().digest;
  if (signature_blob && (!last.signature || !digest || last.signature_digest != digest)) {
    last.signature = nullptr;
    if (FAILED(device->CreateRootSignature(0, signature_blob, signature_size, __uuidof(ID3D12RootSignature),
                                           (void **)&last.signature)))
      return false;
    last.signature_digest = digest;
  }
  auto signature = signature_blob ? last.signature.ptr() : nullptr;
  PipelineStateStream stream{};
  std::array<D3D12_VIEW_INSTANCE_LOCATION, D3D12_MAX_VIEW_INSTANCE_COUNT> locations;
  std::array<UINT, D3D12_SO_BUFFER_SLOT_COUNT> strides;
  std::vector<D3D12_SO_DECLARATION_ENTRY> outputs;
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  if (compute) {
    stream.desc_cs = r.get<D3D12_COMPUTE_PIPELINE_STATE_DESC>();
    if (!load(&stream.desc_cs.CS.pShaderBytecode, &stream.desc_cs.CS.BytecodeLength) ||
        !stream.desc_cs.CS.pShaderBytecode)
      return false;
    stream.desc_cs.CachedPSO = {};
    stream.desc_cs.pRootSignature = signature;
  } else {
    auto &g = stream.desc_graphics;
    g = r.get<D3D12_GRAPHICS_PIPELINE_STATE_DESC>();
    g.CachedPSO = {};
    if (!r.ok || g.InputLayout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT ||
        g.StreamOutput.NumStrides > strides.size() ||
        g.StreamOutput.NumEntries > size_t(r.end - r.at) / (sizeof(uint64_t) + sizeof(D3D12_SO_DECLARATION_ENTRY)))
      return false;
    for (auto into : {&g.VS, &g.PS, &g.DS, &g.HS, &g.GS, &stream.desc_as, &stream.desc_ms})
      if (!load(&into->pShaderBytecode, &into->BytecodeLength))
        return false;
    outputs.resize(g.StreamOutput.NumEntries);
    for (auto &entry : outputs) {
      auto name = r.text();
      entry = r.get<D3D12_SO_DECLARATION_ENTRY>();
      entry.SemanticName = name;
    }
    g.StreamOutput.pSODeclaration = outputs.data();
    size_t strides_size = 0;
    auto data = r.blob(&strides_size);
    if (!r.ok || strides_size != g.StreamOutput.NumStrides * sizeof(UINT))
      return false;
    if (data)
      memcpy(strides.data(), data, strides_size);
    g.StreamOutput.pBufferStrides = data ? strides.data() : nullptr;
    elements.resize(g.InputLayout.NumElements);
    for (auto &element : elements) {
      auto name = r.text();
      element = r.get<D3D12_INPUT_ELEMENT_DESC>();
      element.SemanticName = name;
    }
    g.InputLayout.pInputElementDescs = elements.data();
    stream.depth_bounds = r.get<uint8_t>();
    if (r.get<uint8_t>())
      stream.depth_stencil2 = r.get<D3D12_DEPTH_STENCIL_DESC2>();
    if (format == kFormatViews) {
      auto &views = stream.views;
      views.ViewInstanceCount = r.get<UINT>();
      if (!views.ViewInstanceCount || views.ViewInstanceCount > locations.size())
        return false;
      views.Flags = r.get<decltype(views.Flags)>();
      for (UINT i = 0; i < views.ViewInstanceCount; i++)
        locations[i] = r.get<D3D12_VIEW_INSTANCE_LOCATION>();
      views.pViewInstanceLocations = locations.data();
    }
    g.pRootSignature = signature;
  }
  if (!r.ok || r.at != r.end)
    return false;
  struct Expected {
    explicit Expected(const Sha1Digest &key) { expected = &key; }
    ~Expected() { expected = nullptr; }
  } match(key);
  Com<ID3D12PipelineState> made;
  if (FAILED(stream.Create(device, __uuidof(ID3D12PipelineState), (void **)&made)) || !made)
    return false;
  if (compute)
    return static_cast<MTLD3D12ComputePipelineState *>(made.ptr())->WaitPipeline();
  auto pipeline = static_cast<MTLD3D12GraphicsPipelineState *>(made.ptr());
  return device->InArchive(pipeline->archive_key) || pipeline->WaitForPrebuiltPipelines();
}

// waits until a pipeline may be made: false once macOS is short of memory, or the application released the device
bool
Turn(MTLD3D12Device *device, ReplayInputs &last) {
  while (CompileJob::ApplicationCompiles() || !device->ArchiveHasRoom()) {
    if (memory::Governing() || !device->Referenced())
      return false;
    last.slots.clear();
    last.signature = nullptr;
    Sleep(100);
  }
  return !memory::Governing() && device->Referenced();
}

// the replay's last line, once its last thread has ended with each recorded pipeline taken
void
Ended(Replay &replay) {
  if (replay.running.fetch_sub(1) != 1 || replay.next.load() < replay.keys.size())
    return;
  WARN(
      "pipeline replay: made ", replay.made.load(), " pipelines, ", replay.failed.load(), " failed, ",
      replay.marked.load(), " already marked, in ",
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - replay.start).count(),
      " ms"
  );
}

// makes the pipelines of `replay` that no thread has taken yet
void
MakeRest(MTLD3D12Device *device, Replay &replay) try {
  CompileJob::EnterBackground();
  device->KeepsArchive();
  ReplayInputs last;
  std::string bytes;
  auto &keys = replay.keys;
  // a thread takes a pipeline once it may make it: the next device goes on with those not taken
  for (size_t at; replay.next.load() < keys.size() && Turn(device, last) &&
                  (at = replay.next.fetch_add(1)) < keys.size();) {
    auto &key = keys[at];
    // a mark saves replay work only. the first draw still asks Metal and compiles on a miss
    if (device->InArchive(key) ||
        device->InArchive(ChooseSamplerVariant(device, key, device->UnusedSamplerEmulations()).key)) {
      replay.marked++;
      continue;
    }
    (Make(device, key, replay.reader, last, bytes) ? replay.made : replay.failed)++;
  }
} catch (const std::exception &error) {
  WARN("pipeline replay: worker stopped: ", error.what());
}

// one of the replay's threads, `held` its reference to the device
void
Body(Com<MTLD3D12Device, false> &held, Replay &replay, Threads &threads) {
  HANDLE self = nullptr;
  DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, FALSE, DUPLICATE_SAME_ACCESS);
  {
    std::lock_guard lock(threads.mutex);
    SetThreadPriority(GetCurrentThread(), threads.priority);
    if (self)
      threads.handles.push_back(self);
  }
  WMTSetThreadQoS(0);
  replaying = true;
  MakeRest(held.ptr(), replay);
  Ended(replay);
  if (self) {
    std::lock_guard lock(threads.mutex);
    std::erase(threads.handles, self);
    CloseHandle(self);
  }
  // a release waiting for the threads holds the device until the last has let it go, and the count outlives the device
  held = nullptr;
  if (!--threads.count)
    threads.count.notify_all();
}

// the replay's threads on `device`, a quarter of the CPUs at background QoS. they hold it by private references, as
// what they make does (MTLD3D12PipelineObject), and take no more pipelines once the application has released it: the
// count the application sees is its own, and its next D3D12CreateDevice makes a new device, which goes on with the
// rest. its last release waits for them (MTLD3D12Device::replay_threads, Wait)
void
Run(MTLD3D12Device *device, const std::shared_ptr<Replay> &replay) {
  size_t from = replay->next.load();
  if (from >= replay->keys.size())
    return;
  const auto left = replay->keys.size() - from;
  const auto count = std::min<size_t>(left, std::max(1u, mullion::thread::hardware_concurrency() / 4));
  WARN(
      "pipeline replay: checking ", left, " of ", replay->keys.size(), " recorded pipelines on ", count, " threads"
  );
  if (!device->replay_threads)
    device->replay_threads = std::make_shared<Threads>();
  auto threads = device->replay_threads;
  threads->handles.reserve(count);
  for (size_t i = 0; i < count; i++) {
    // counted before the thread starts, since it may end at once
    replay->running++;
    threads->count++;
    try {
      mullion::thread([held = Com<MTLD3D12Device, false>(device), replay, threads]() mutable {
        Body(held, *replay, *threads);
      }).detach();
    } catch (const std::exception &error) {
      WARN("pipeline replay: ", error.what());
      Ended(*replay);
      if (!--threads->count)
        threads->count.notify_all();
      break;
    }
  }
}

} // namespace

bool
Replaying() {
  return replaying;
}

void
Wait(Threads &threads) {
  // the replay's threads take a raised Windows priority at once, also while they wait for a compile: Wine sets their
  // Mach policies from it, the throughput and latency QoS tiers included (server/thread.c). it reaches them only, not
  // the compile pool's thread that runs a compile they wait for (CompileJob, below normal), and where Wine leaves
  // the scheduling to macOS (mullion_qos.hpp) not their QoS class, which only a thread itself changes. at most highest:
  // a time-critical releaser would make them non-timeshare
  {
    std::lock_guard lock(threads.mutex);
    int own = GetThreadPriority(GetCurrentThread());
    int priority = std::min<int>(own, THREAD_PRIORITY_HIGHEST);
    if (own != THREAD_PRIORITY_ERROR_RETURN && priority > threads.priority) {
      threads.priority = priority;
      for (auto handle : threads.handles)
        SetThreadPriority(handle, priority);
    }
  }
  uint32_t left = threads.count.load();
  if (!left)
    return;
  auto start = std::chrono::steady_clock::now();
  for (uint32_t running = left; running; running = threads.count.load())
    threads.count.wait(running);
  WARN(
      "pipeline replay: the device's last release waited ",
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count(),
      " ms for ", left, " threads"
  );
}

void
Record(MTLD3D12Device *device, const PipelineStateStream &stream, const Sha1Digest &key,
       std::initializer_list<const PipelineShader *> stages) {
  if (replaying || !device->recorder)
    return;
  auto &recorder = *device->recorder;
  auto writer = recorder.writer;
  {
    std::lock_guard lock(recorder.mutex);
    if (!recorder.keys.insert(key).second)
      return;
  }
  auto bytes = Serialize(stream, stages, recorder, writer);
  auto digest = Sha1HashState::compute(bytes.data(), bytes.size());
  bytes.append(reinterpret_cast<const char *>(digest.data), sizeof(digest));
  // the record before the list that names it, in the writer's order
  writer.set(RecordKey(key), WMT::MakeDispatchData(bytes.data(), bytes.size()));
  std::lock_guard lock(recorder.mutex);
  recorder.current.push_back(key);
  writer.set(PartKey(recorder.part),
             WMT::MakeDispatchData(recorder.current.data(), recorder.current.size() * sizeof(Sha1Digest)));
  if (recorder.current.size() >= kPart) {
    recorder.part++;
    recorder.current.clear();
  }
}

void
Prebuild(MTLD3D12Device *device) try {
  auto &cache = ShaderCache::getInstance();
  auto reader = cache.getReader();
  if (!reader)
    return;
  // device creation holds the singleton lock. devices sharing the same store append to one list
  // for its lifetime, loaded before the first device is published
  static std::unordered_map<ShaderCache *, Recorder> recorders;
  auto [entry, first] = recorders.try_emplace(&cache);
  auto &recorder = entry->second;
  {
    std::lock_guard lock(recorder.mutex);
    if (first) {
      uint32_t known;
      if (auto stored = reader.get(SamplersKey()); stored && stored.getBytes(&known, sizeof(known)) == sizeof(known))
        recorder.sampler_emulations = known & MTLD3D12Device::kSamplerEmulations;
    }
    device->prior_sampler_emulations = recorder.sampler_emulations;
  }
  if (!first) {
    if (recorder.writer)
      device->recorder = &recorder;
    // a device made once the application released the one the replay ran on goes on with it. one device's threads at
    // a time: a device of another adapter made while they run leaves them the list, at a quarter of the CPUs, and when
    // their device is released first the rest waits for the next device made. that loses warm-up, nothing else
    if (recorder.replay && !recorder.replay->running.load())
      Run(device, recorder.replay);
    return;
  }
  auto replay = std::make_shared<Replay>();
  replay->reader = reader;
  auto &keys = replay->keys;
  Sha1Digest part[kPart];
  size_t count = kPart;
  while (auto stored = reader.get(PartKey(recorder.part))) {
    auto size = stored.getBytes(part, sizeof(part));
    if (!size || size > sizeof(part) || size % sizeof(Sha1Digest)) {
      WARN("pipeline replay: invalid list part ", recorder.part, " of ", size, " bytes, leaving the store alone");
      return;
    }
    count = size / sizeof(Sha1Digest);
    keys.insert(keys.end(), part, part + count);
    recorder.part++;
  }
  if (count < kPart) {
    recorder.part--;
    recorder.current.assign(part, part + count);
  }
  recorder.writer = cache.getWriter();
  if (recorder.writer)
    device->recorder = &recorder;
  if (keys.empty())
    return;
  recorder.keys.reserve(keys.size());
  recorder.keys.insert(keys.begin(), keys.end());
  recorder.replay = replay;
  Run(device, replay);
} catch (const std::exception &error) {
  WARN("pipeline replay: stopped scheduling: ", error.what());
}

} // namespace mullion::replay

void
mullion::MTLD3D12Device::NeedSamplerEmulations(unsigned emulations) {
  if (!(emulations & ~sampler_emulations))
    return;
  sampler_emulations |= emulations;
  if (!recorder)
    return;
  std::lock_guard lock(recorder->mutex);
  auto &known = recorder->sampler_emulations;
  if (!(emulations & ~known))
    return;
  known |= emulations;
  recorder->writer.set(replay::SamplersKey(), WMT::MakeDispatchData(&known, sizeof(known)));
}
