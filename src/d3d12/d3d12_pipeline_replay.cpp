#include "d3d12_pipeline.hpp"
#include "d3d12_device.hpp"
#include "d3d12_deferred_pipeline.hpp"
#include "mullion_memory.hpp"
#include "mullion_qos.hpp"
#include "mullion_shader_cache.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <atomic>
#include <cstring>
#include <deque>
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

struct Recorder {
  WMT::CacheWriter writer;
  mullion::mutex mutex;
  std::unordered_set<Sha1Digest> keys;
  std::unordered_set<Sha1Digest> blobs;
  uint32_t sampler_emulations = 0;
  uint32_t part = 0;
  std::vector<Sha1Digest> current;
};

namespace {

constexpr char kRecordMagic[] = "REPLAYPS";
constexpr char kListMagic[] = "REPLAYLS";
constexpr char kBlobMagic[] = "REPLAYBL";
constexpr char kSamplersMagic[] = "SAMPLERS";
constexpr uint32_t kFormatLegacy = 1;
constexpr uint32_t kFormat = 2;
// a list part holds this many keys: each new pipeline writes the part it lands in again, not the whole list
constexpr uint32_t kPart = 256;

thread_local bool replaying = false;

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
  // into `keep`, which outlives the description that points into it
  const char *
  blob(std::deque<std::string> &keep, size_t *size = nullptr) {
    auto length = get<uint64_t>();
    if (!ok || uint64_t(end - at) < length) {
      ok = false;
      return nullptr;
    }
    if (size)
      *size = length;
    if (!length)
      return nullptr;
    auto data = keep.emplace_back(at, length).data();
    at += length;
    return data;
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
  Sha1Digest digest;
  std::string bytes;
};

struct ReplayInputs {
  std::deque<ReplayInput> slots;
  Sha1Digest signature_digest;
  Com<ID3D12RootSignature> signature;
};

bool
LoadBlob(
    Reader &r, uint32_t format, WMT::CacheReader &reader, std::deque<std::string> &keep,
    ReplayInput &last, const void **out_data, size_t *out_size
) {
  *out_data = nullptr;
  *out_size = 0;
  if (format == kFormatLegacy) {
    *out_data = r.blob(keep, out_size);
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
  if (last.bytes.empty() || last.digest != digest) {
    auto stored = reader.get(BlobKey(digest));
    if (!stored)
      return false;
    std::string bytes(stored.getBytes(nullptr, 0), '\0');
    if (bytes.empty())
      return false;
    stored.getBytes(bytes.data(), bytes.size());
    if (Sha1HashState::compute(bytes.data(), bytes.size()) != digest)
      return false;
    last = {digest, std::move(bytes)};
  }
  *out_data = last.bytes.data();
  *out_size = last.bytes.size();
  return true;
}

std::string
Serialize(const PipelineStateStream &stream, std::initializer_list<const PipelineShader *> stages, Recorder &recorder,
          WMT::CacheWriter &writer) {
  Writer w;
  w.put(kFormat);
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
  return std::move(w.bytes);
}

// a recorded pipeline, made again: false when the record is not whole or not of this build's format
bool
Make(MTLD3D12Device *device, const std::string &bytes, WMT::CacheReader &reader, ReplayInputs &last) {
  Reader r{bytes.data(), bytes.data() + bytes.size()};
  std::deque<std::string> keep;
  uint32_t format = r.get<uint32_t>();
  if ((format != kFormat && format != kFormatLegacy) || !r.ok)
    return false;
  bool compute = r.get<uint8_t>();
  size_t slot = 0;
  auto load = [&](const void **data, size_t *size) {
    if (slot == last.slots.size())
      last.slots.emplace_back();
    return LoadBlob(r, format, reader, keep, last.slots[slot++], data, size);
  };
  const void *signature_blob = nullptr;
  size_t signature_size = 0;
  if (!load(&signature_blob, &signature_size))
    return false;
  Com<ID3D12RootSignature> local;
  auto &signature = format == kFormatLegacy || !signature_blob ? local : last.signature;
  if (signature_blob && (!signature || last.signature_digest != last.slots.front().digest)) {
    signature = nullptr;
    if (FAILED(device->CreateRootSignature(0, signature_blob, signature_size, __uuidof(ID3D12RootSignature),
                                           (void **)&signature)))
      return false;
    if (format != kFormatLegacy)
      last.signature_digest = last.slots.front().digest;
  }
  PipelineStateStream stream{};
  std::vector<D3D12_SO_DECLARATION_ENTRY> outputs;
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  if (compute) {
    stream.desc_cs = r.get<D3D12_COMPUTE_PIPELINE_STATE_DESC>();
    if (!load(&stream.desc_cs.CS.pShaderBytecode, &stream.desc_cs.CS.BytecodeLength))
      return false;
    stream.desc_cs.pRootSignature = signature.ptr();
  } else {
    auto &g = stream.desc_graphics;
    g = r.get<D3D12_GRAPHICS_PIPELINE_STATE_DESC>();
    for (auto into : {&g.VS, &g.PS, &g.DS, &g.HS, &g.GS, &stream.desc_as, &stream.desc_ms})
      if (!load(&into->pShaderBytecode, &into->BytecodeLength))
        return false;
    outputs.resize(g.StreamOutput.NumEntries);
    for (auto &entry : outputs) {
      auto name = r.blob(keep);
      entry = r.get<D3D12_SO_DECLARATION_ENTRY>();
      entry.SemanticName = name;
    }
    g.StreamOutput.pSODeclaration = outputs.data();
    size_t strides_size = 0;
    g.StreamOutput.pBufferStrides = (const UINT *)r.blob(keep, &strides_size);
    if (strides_size != g.StreamOutput.NumStrides * sizeof(UINT))
      return false;
    elements.resize(g.InputLayout.NumElements);
    for (auto &element : elements) {
      auto name = r.blob(keep);
      element = r.get<D3D12_INPUT_ELEMENT_DESC>();
      element.SemanticName = name;
    }
    g.InputLayout.pInputElementDescs = elements.data();
    stream.depth_bounds = r.get<uint8_t>();
    if (r.get<uint8_t>())
      stream.depth_stencil2 = r.get<D3D12_DEPTH_STENCIL_DESC2>();
    g.pRootSignature = signature.ptr();
  }
  if (!r.ok || r.at != r.end)
    return false;
  Com<ID3D12PipelineState> made;
  if (FAILED(stream.Create(device, __uuidof(ID3D12PipelineState), (void **)&made)) || !made)
    return false;
  if (compute)
    return static_cast<MTLD3D12ComputePipelineState *>(made.ptr())->WaitPipeline();
  auto pipeline = static_cast<MTLD3D12GraphicsPipelineState *>(made.ptr());
  return device->InArchive(pipeline->archive_key) || pipeline->WaitForPrebuiltPipelines();
}

// waits until a pipeline may be made: false once macOS is short of memory
bool
Turn(MTLD3D12Device *device, ReplayInputs &last) {
  while (DeferredPipeline::ApplicationCompiles() || !device->ArchiveHasRoom()) {
    if (memory::Governing())
      return false;
    last.slots.clear();
    last.signature = nullptr;
    Sleep(100);
  }
  return !memory::Governing();
}

} // namespace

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
Prebuild(MTLD3D12Device *device) {
  auto &cache = ShaderCache::getInstance(WMTMetalVersion(device->GetMetalVersion()));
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
    device->sampler_emulations = recorder.sampler_emulations;
  }
  if (!first) {
    if (recorder.writer)
      device->recorder = &recorder;
    return;
  }
  auto keys = std::make_shared<std::vector<Sha1Digest>>();
  Sha1Digest part[kPart];
  size_t count = kPart;
  while (auto stored = reader.get(PartKey(recorder.part))) {
    auto size = stored.getBytes(part, sizeof(part));
    if (!size || size > sizeof(part) || size % sizeof(Sha1Digest)) {
      WARN("pipeline replay: invalid list part ", recorder.part, " of ", size, " bytes, leaving the store alone");
      return;
    }
    count = size / sizeof(Sha1Digest);
    keys->insert(keys->end(), part, part + count);
    recorder.part++;
  }
  if (count < kPart) {
    recorder.part--;
    recorder.current.assign(part, part + count);
  }
  recorder.writer = cache.getWriter();
  if (recorder.writer)
    device->recorder = &recorder;
  if (keys->empty())
    return;
  recorder.keys.reserve(keys->size());
  recorder.keys.insert(keys->begin(), keys->end());
  // a quarter of the CPUs, at background QoS
  int threads = std::max<int>(1, mullion::thread::hardware_concurrency() / 4);
  auto next = std::make_shared<std::atomic<size_t>>(0);
  auto made = std::make_shared<std::atomic<size_t>>(0), failed = std::make_shared<std::atomic<size_t>>(0);
  auto kept = std::make_shared<std::atomic<size_t>>(0);
  auto running = std::make_shared<std::atomic<int>>(threads);
  WARN("pipeline replay: checking ", keys->size(), " recorded pipelines on ", threads, " threads");
  Com<MTLD3D12Device> held = device;
  for (int i = 0; i < threads; i++) {
    mullion::thread([=]() mutable {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
      WMTSetThreadQoS(0);
      replaying = true;
      DeferredPipeline::EnterBackground();
      held->KeepsArchive();
      auto start = std::chrono::steady_clock::now();
      ReplayInputs last;
      for (size_t at; (at = next->fetch_add(1)) < keys->size();) {
        auto &key = (*keys)[at];
        // a mark saves replay work only. the first draw still asks Metal and compiles on a miss
        if (held->InArchive(key) || held->InArchive(SamplerVariantKey(key, held->UnusedSamplerEmulations()))) {
          kept->fetch_add(1);
          continue;
        }
        if (!Turn(held.ptr(), last))
          break;
        auto stored = reader.get(RecordKey(key));
        bool ok = false;
        if (stored) {
          std::string bytes(stored.getBytes(nullptr, 0), '\0');
          stored.getBytes(bytes.data(), bytes.size());
          if (bytes.size() > sizeof(Sha1Digest)) {
            size_t body = bytes.size() - sizeof(Sha1Digest);
            if (!memcmp(Sha1HashState::compute(bytes.data(), body).data, bytes.data() + body, sizeof(Sha1Digest))) {
              bytes.resize(body);
              ok = Make(held.ptr(), bytes, reader, last);
            }
          }
        }
        (ok ? made : failed)->fetch_add(1);
      }
      if (running->fetch_sub(1) == 1)
        WARN(
            "pipeline replay: made ", made->load(), " pipelines, ", failed->load(), " failed, ", kept->load(),
            " archived already, of ", keys->size(), ", in ",
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count(),
            " ms"
        );
    }).detach();
  }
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
