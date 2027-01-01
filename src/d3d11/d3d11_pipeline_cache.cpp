#include "d3d11_pipeline_cache.hpp"
#include "airconv_public.h"
#include "d3d11_device.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_pipeline.hpp"
#include "mullion_input_layout.hpp"
#include "mullion_memory.hpp"
#include "mullion_shader_cache.hpp"
#include "mullion_stream_output.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "mullion_tasks.hpp"
#include "log/log.hpp"
#include "sha1/sha1_util.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include "util_md5.hpp"
#include "util_string.hpp"
#include "../d3d10/d3d10_shader.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <optional>
#include "../d3d10/d3d10_input_layout.hpp"
#include <cstring>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

namespace mullion {

class MTLD3D11InputLayout final
    : public MTLD3D11DeviceChild<IMTLD3D11InputLayout> {
public:
  MTLD3D11InputLayout(MTLD3D11Device *device, ManagedInputLayout input_layout)
      : MTLD3D11DeviceChild<IMTLD3D11InputLayout>(device),
        input_layout(input_layout), d3d10(this) {}

  ~MTLD3D11InputLayout() {}

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    return QueryDeviceChild(
        this, &d3d10, Interfaces<ID3D11InputLayout, IMTLD3D11InputLayout>{}, Interfaces<ID3D10InputLayout>{},
        "D3D11InputLayout", riid, ppvObject
    );
  }

  ManagedInputLayout GetManagedInputLayout() override { return input_layout; }

private:
  ManagedInputLayout input_layout;
  MTLD3D10InputLayout d3d10;
};

class PipelineCache : public MTLD3D11PipelineCacheBase {

  // Bounded binary archive sharding mirrors D3D12: Metal maps each open archive file into RAM and retains added
  // descriptors until release, so shards stay small, open shards stay capped, and writes debounce during compile bursts.
  static constexpr uint32_t kPipelinesPerArchive = 32;
  static constexpr size_t kOpenShards = 16;
  static constexpr size_t kOpenShardsShort = 4;
  static constexpr uint32_t kMaxArchiveAdds = 1024;
  static constexpr size_t kIdlePending = 2 * kPipelinesPerArchive;

  struct ArchiveShard {
    explicit ArchiveShard(uint64_t file) : file(file) {}
    uint64_t file;
    std::once_flag opened;
    WMT::Reference<WMT::BinaryArchive> archive;
  };

  // Heap-owned archive state so a detached writer during module detachment never touches destroyed PipelineCache members.
  struct ArchiveState {
    ArchiveState(ShaderCache &scache, WMT::Device mtl_device, WMTMetalVersion metal_version, std::string archive_path) :
        scache(scache),
        mtl_device(mtl_device),
        metal_version(metal_version),
        archive_path(std::move(archive_path)) {}

    ShaderCache &scache;
    WMT::Reference<WMT::Device> mtl_device;
    const WMTMetalVersion metal_version;
    const std::string archive_path;

    mullion::mutex shards_lock;
    std::vector<std::shared_ptr<ArchiveShard>> open_shards;
    std::unordered_set<uint64_t> archive_files;

    mullion::mutex mutex;
    mullion::condition_variable changed;
    std::deque<std::pair<WMT::Reference<WMT::Object>, Sha1Digest>> adds;
    std::atomic<uint32_t> places{0};
    std::chrono::steady_clock::time_point ready{};
    bool closing = false;
    std::atomic<bool> detached{false};

    std::string
    ShardPath(uint64_t file) const {
      return str::format(archive_path, file, ".metallib");
    }

    Sha1Digest
    ArchiveKey(const Sha1Digest &key) const {
      Sha1HashState h;
      h.update(key);
      h.update(uint32_t(metal_version));
      return h.final();
    }
  };

  class CachedSM50Shader final : public Shader {
    PipelineCache *cache;
    std::once_flag initialize_;
    Sha1Digest sha1_;
    std::unordered_map<ShaderVariant, std::unique_ptr<CompiledShader>> variants;
    // a pipeline asks for variants where it is made, and again where it is built
    CpuMutex variants_mutex;

  public:
    CachedSM50Shader(PipelineCache *cache, ShaderSource &&source, const Sha1Digest &hash, ShaderReflection &&info)
        : Shader(std::move(info), std::move(source)), cache(cache), sha1_(hash) {}

    sm50_shader_t handle() final {
      std::call_once(initialize_, [this] {
        if (source_.parsed)
          return;
        SM50Error err;
        MTL_SHADER_REFLECTION reflection;
        if (SM50Initialize(source_.bytes.data(), source_.bytes.size(), &source_.parsed, &reflection, &err))
          ERR("Failed to initialize shader ", sha1_.string(), ": ", SM50GetErrorMessageString(err));
#ifndef MULLION_DEBUG
        std::string().swap(source_.bytes);
#endif
      });
      return source_.parsed;
    }

    virtual CompiledShader *get_shader(ShaderVariant variant) {
      std::lock_guard lock(variants_mutex);
      auto c = variants.try_emplace(variant);
      if (c.second) {
        c.first->second = std::visit(
            [=, this](auto var) {
              return CreateVariantShader(cache->device, this, var);
            },
            variant);
        cache->scheduler_->submit(c.first->second.get());
      }
      return c.first->second.get();
    }
    virtual const Sha1Digest &sha1() { return sha1_; };

#ifdef MULLION_DEBUG
    void dump() final {
      auto name = "shader_dump_" + sha1_.string() + ".cso";
      std::ofstream out(name, std::ios::binary);
      out.write(source_.bytes.data(), source_.bytes.size());
      out.close();
      if (out)
        WARN("shader dumped to ./", name);
      else
        ERR("Failed to write shader to ./", name);
    }
#else
    virtual void dump() {}
#endif
  };

  ShaderCache& scache_;

  MTLD3D11Device *device;
  const WMTMetalVersion metal_version_;

  std::once_flag archive_opened_;
  std::atomic<bool> archive_kept_{false};
  std::shared_ptr<ArchiveState> archive_state_;
  mullion::thread archive_writer_;

  StateObjectCache<D3D11_BLEND_DESC1, IMTLD3D11BlendState> blend_states;

  // the key owns its layout's elements. entries survive rehash and live until device teardown.
  std::unordered_map<MTL_INPUT_LAYOUT_DESC, InputLayout> input_layouts;
  mullion::mutex mutex_ia_;

  StateObjectCache<MTL_STREAM_OUTPUT_DESC, IMTLD3D11StreamOutputLayout>
      so_layouts;
  mullion::mutex mutex_so_;

  std::unordered_map<Sha1Digest, std::unique_ptr<CachedSM50Shader>> shaders_;
  mullion::shared_mutex mutex_shares;

  template <typename Key, typename Pipeline> struct Pipelines {
    std::unordered_map<Key, std::unique_ptr<Pipeline>> made;
    mullion::mutex mutex;
  };
  Pipelines<MTL_GRAPHICS_PIPELINE_DESC, MTLCompiledGraphicsPipeline> graphics_;
  Pipelines<ManagedShader, MTLCompiledComputePipeline> compute_;

  // destroyed first, while every queued shader and pipeline is still alive.
  std::once_flag start_compiler_;
  std::optional<PipelineCompiler> scheduler_;

  CachedSM50Shader *CreateShader(const void *pBytecode,
                                 uint32_t BytecodeLength) {
    auto sha1 = Sha1HashState::compute(pBytecode, BytecodeLength);
    {
      std::shared_lock<mullion::shared_mutex> lock(mutex_shares);
      auto result = shaders_.find(sha1);
      if (result != shaders_.end()) {
        return result->second.get();
      }
    }
    // the reflection of a shader seen in an earlier process leaves its bytecode unparsed, until a variant of it has to
    // be converted
    ShaderReflection info;
    ShaderSource source;
    if (!scache_.getReflection(sha1, info)) {
      SM50Error err;
      MTL_SHADER_REFLECTION reflection;
      if (SM50Initialize(pBytecode, BytecodeLength, &source.parsed, &reflection, &err)) {
        ERR("Failed to initialize shader: ", SM50GetErrorMessageString(err));
        return nullptr;
      }
      info = ReadShaderReflection(source.parsed, reflection);
      scache_.setReflection(sha1, info);
    }
#ifndef MULLION_DEBUG
    if (!source.parsed)
#endif
      source.bytes.assign(static_cast<const char *>(pBytecode), BytecodeLength);
    auto shader = std::make_unique<CachedSM50Shader>(this, std::move(source), sha1, std::move(info));
    std::unique_lock lock(mutex_shares);
    return shaders_.try_emplace(sha1, std::move(shader)).first->second.get();
  }

  // the stage a container's code is of, which each Create call takes its own of (Wine's test_stream_output has a
  // geometry shader made of vertex bytecode refused on Windows)
  std::optional<microsoft::D3D10_SB_TOKENIZED_PROGRAM_TYPE>
  Stage(const void *pBytecode, uint32_t BytecodeLength) {
    using namespace microsoft;
    CDXBCParser parser;
    // Direct3D refuses a container that is not what its hash says before it reads anything else of it
    if (FAILED(parser.ReadDXBC(pBytecode, BytecodeLength)) ||
        memcmp(parser.GetHash(), md5::hashDxbcBinary(pBytecode, BytecodeLength).data.data(), sizeof(DXBCHash)))
      return {};
    auto code = parser.FindNextMatchingBlob(DXBC_GenericShaderEx);
    if (code == DXBC_BLOB_NOT_FOUND)
      code = parser.FindNextMatchingBlob(DXBC_GenericShader);
    if (code == DXBC_BLOB_NOT_FOUND)
      return {};
    auto token = *(const uint32_t *)parser.GetBlob(code);
    auto stage = DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(token);
    auto major = DECODE_D3D10_SB_TOKENIZED_PROGRAM_MAJOR_VERSION(token);
    auto minor = DECODE_D3D10_SB_TOKENIZED_PROGRAM_MINOR_VERSION(token);
    // Microsoft Learn, Specifying Compiler Targets: SM4.0/4.1/5.0 require FL10.0/10.1/11.0; FL9 uses level_9 code
    if (major < 4 || major > 5 || minor > (major == 4 ? 1u : 0u) ||
        (major < 5 && (stage == D3D11_SB_HULL_SHADER || stage == D3D11_SB_DOMAIN_SHADER)))
      return {};
    auto minimum = major == 5 ? D3D_FEATURE_LEVEL_11_0
                   : minor    ? D3D_FEATURE_LEVEL_10_1
                   : (stage == D3D10_SB_VERTEX_SHADER || stage == D3D10_SB_PIXEL_SHADER) &&
                           parser.FindNextMatchingBlob(DXBC_FeatureLevel9Shader) != DXBC_BLOB_NOT_FOUND
                       ? D3D_FEATURE_LEVEL_9_1
                       : D3D_FEATURE_LEVEL_10_0;
    if (device->GetFeatureLevel() < minimum)
      return {};
    return stage;
  }

  // a shader of `stage` whose code is of that stage. SV_InnerCoverage needs conservative rasterization tier 3, which
  // D3D11 here does not report (ConservativeRasterizationTier): a pixel shader the device cannot run is refused
  template <typename Shader, typename Interface>
  HRESULT
  AddShader(
      microsoft::D3D10_SB_TOKENIZED_PROGRAM_TYPE stage, const void *pBytecode, uint32_t BytecodeLength,
      Interface **ppShader
  ) {
    if (Stage(pBytecode, BytecodeLength) != stage)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader ||
        (stage == microsoft::D3D10_SB_PIXEL_SHADER && managed_shader->reflection().PixelShader.InnerCoverage))
      return E_INVALIDARG;
    if (!ppShader)
      return S_FALSE;
    // a draw requires a vertex shader and a dispatch requires a compute shader. start before publishing either,
    // so a failed worker launch leaves no variant in the cache waiting for a compiler.
    if constexpr (std::is_same_v<Interface, ID3D11VertexShader> || std::is_same_v<Interface, ID3D11ComputeShader>) {
      try {
        std::call_once(start_compiler_, [this] { scheduler_.emplace(); });
      } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
      } catch (const MTLD3DError &error) {
        ERR("Failed to start shader compiler: ", error.what());
        return E_FAIL;
      }
    }
    *ppShader = ref(new Shader(device, managed_shader));
    // a compute pipeline depends only on its shader, so queue its compile now (usually on a loading screen) instead
    // of at the first dispatch; the dispatch still waits for it, nothing is skipped
    if constexpr (std::is_same_v<Interface, ID3D11ComputeShader>)
      ComputePipeline(managed_shader);
    return S_OK;
  }

  HRESULT
  AddVertexShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11VertexShader **ppShader) override {
    return AddShader<TShaderBase<ID3D11VertexShader, MTLD3D10VertexShader>>(
        microsoft::D3D10_SB_VERTEX_SHADER, pBytecode, BytecodeLength, ppShader
    );
  }

  HRESULT
  AddPixelShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11PixelShader **ppShader) override {
    return AddShader<TShaderBase<ID3D11PixelShader, MTLD3D10PixelShader>>(
        microsoft::D3D10_SB_PIXEL_SHADER, pBytecode, BytecodeLength, ppShader
    );
  }

  HRESULT
  AddHullShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11HullShader **ppShader) override {
    return AddShader<TShaderBase<ID3D11HullShader>>(
        microsoft::D3D11_SB_HULL_SHADER, pBytecode, BytecodeLength, ppShader
    );
  }

  HRESULT
  AddDomainShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11DomainShader **ppShader) override {
    return AddShader<TShaderBase<ID3D11DomainShader>>(
        microsoft::D3D11_SB_DOMAIN_SHADER, pBytecode, BytecodeLength, ppShader
    );
  }

  HRESULT
  AddGeometryShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11GeometryShader **ppShader) override {
    return AddShader<TShaderBase<ID3D11GeometryShader, MTLD3D10GeometryShader>>(
        microsoft::D3D10_SB_GEOMETRY_SHADER, pBytecode, BytecodeLength, ppShader
    );
  }

  HRESULT
  AddComputeShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11ComputeShader **ppShader) override {
    return AddShader<TShaderBase<ID3D11ComputeShader>>(
        microsoft::D3D11_SB_COMPUTE_SHADER, pBytecode, BytecodeLength, ppShader
    );
  }

  HRESULT AddInputLayout(const void *pShaderBytecodeWithInputSignature,
                         const D3D11_INPUT_ELEMENT_DESC *pInputElementDesc,
                         UINT NumElements,
                         IMTLD3D11InputLayout **ppInputLayout) override {
    MTL_INPUT_LAYOUT_DESC elements;
    uint32_t slots;
    HRESULT hr = ExtractInputLayout(
        device->GetMTLDevice(), pShaderBytecodeWithInputSignature,
        std::span(pInputElementDesc, NumElements), device->vertex_inputs.slots, elements, slots
    );
    if (FAILED(hr))
      return hr;
    if (!ppInputLayout)
      return S_FALSE;

    std::lock_guard<mullion::mutex> lock(mutex_ia_);
    auto [it, created] = input_layouts.try_emplace(std::move(elements));
    if (created) {
      const auto &key = it->first;
      Sha1HashState h;
      h.update(slots).update(key.size());
      for (const auto &element : key)
        h.update(element);
      it->second = {key, slots, h.final()};
    }
    *ppInputLayout = ref(new MTLD3D11InputLayout(device, &it->second));
    return S_OK;
  }

  HRESULT
  AddStreamOutputLayout(const void *pShaderBytecode, UINT BytecodeLength, UINT NumEntries,
                        const D3D11_SO_DECLARATION_ENTRY *pEntries,
                        UINT NumStrides, const UINT *pStrides,
                        UINT RasterizedStream,
                        IMTLD3D11StreamOutputLayout **ppSOLayout) override {
    using namespace microsoft;
    MTL_STREAM_OUTPUT_DESC desc{};
    // the bytecode is the geometry shader, or the stage whose output goes out without one
    auto stage = Stage(pShaderBytecode, BytecodeLength);
    if (!stage || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_0)
      return E_INVALIDARG;
    if (*stage == D3D10_SB_GEOMETRY_SHADER && !(desc.GeometryShader = CreateShader(pShaderBytecode, BytecodeLength)))
      return E_INVALIDARG;
    if (HRESULT hr = ExtractStreamOutputElements(
            pShaderBytecode, std::span(pEntries, NumEntries), std::span(pStrides, NumStrides), desc.Elements
        );
        FAILED(hr))
      return hr;
    for (unsigned i = 0; i < std::min<UINT>(NumStrides, std::size(desc.Strides)); i++)
      desc.Strides[i] = pStrides[i];
    // a slot without a stride takes what its elements, each a component, take
    for (auto &element : desc.Elements)
      if (element.output_slot >= NumStrides)
        desc.Strides[element.output_slot] =
            std::max<uint32_t>(desc.Strides[element.output_slot], element.offset + sizeof(uint32_t));
    desc.RasterizedStream = RasterizedStream;
    std::lock_guard<mullion::mutex> lock(mutex_so_);
    return so_layouts.CreateStateObject(&desc, ppSOLayout);
  };

  HRESULT AddBlendState(const D3D11_BLEND_DESC1 *pBlendDesc,
                        IMTLD3D11BlendState **ppBlendState) override {
    return blend_states.CreateStateObject(pBlendDesc, ppBlendState);
  }

  // the pipeline of `key`, made and queued for compile on its first ask
  template <typename Key, typename Pipeline>
  Pipeline *
  GetOrMake(Pipelines<Key, Pipeline> &pipelines, const Key &key) {
    std::lock_guard lock(pipelines.mutex);
    auto &[kept, pipeline] = *pipelines.made.try_emplace(key).first;
    if (!pipeline) {
      pipeline = std::make_unique<Pipeline>(device, kept);
      scheduler_->submit(pipeline.get());
    }
    return pipeline.get();
  }

  MTLCompiledGraphicsPipeline *
  GraphicsPipeline(const MTL_GRAPHICS_PIPELINE_DESC &desc) override {
    return GetOrMake(graphics_, desc);
  }

  MTLCompiledComputePipeline *
  ComputePipeline(ManagedShader shader) override {
    return GetOrMake(compute_, shader);
  }

  static bool
  SupportsMeshBinaryArchive() {
    static const bool supported = [] {
      uint64_t major = 0;
      WMTGetOSVersion(&major, nullptr, nullptr);
      return major >= 15;
    }();
    return supported;
  }

  // Metal rejects capturing mesh pipelines created with binary archives, so disable archiving during GPU capture.
  static bool
  ArchiveKept() {
    return !ShaderCacheDirectory().empty() && env::getEnvVar("MTL_CAPTURE_ENABLED") != "1";
  }

  static uint64_t
  ArchiveFileName() {
    static std::atomic<uint32_t> written{0};
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const uint64_t seconds = (uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime) / 10000000;
    const uint64_t process = (GetCurrentProcessId() >> 2) & 0xFFFFF;
    return (seconds & 0xFFFFFFFF) << 32 | process << 12 | (written.fetch_add(1, std::memory_order_relaxed) & 0xFFF);
  }

  bool
  KeepsArchive() {
    std::call_once(archive_opened_, [this] {
      if (!ArchiveKept())
        return;
      auto pipelines = str::format(ShaderCacheDirectory(), "d3d11_pipelines_", uint32_t(metal_version_), "_");
      auto archive_path = str::format(pipelines, "v", kMullionShaderCacheVersion, "1_");
      auto state = std::make_shared<ArchiveState>(
          scache_, device->GetMTLDevice(), metal_version_, std::move(archive_path)
      );
      WMT::Reference<WMT::DispatchData> found(WMTRemoveOtherVersions(pipelines.c_str(), state->archive_path.c_str()));
      if (found) {
        std::vector<WMTArchiveFile> files(found.getBytes(nullptr, 0) / sizeof(WMTArchiveFile));
        if (!files.empty()) {
          found.getBytes(files.data(), files.size() * sizeof(WMTArchiveFile));
          for (auto [file, bytes] : files)
            state->archive_files.insert(file);
        }
      }
      try {
        archive_writer_ = mullion::thread([state] { WriteArchive(state); });
      } catch (const MTLD3DError &error) {
        WARN("D3D11 pipeline archive disabled: ", error.what());
        return;
      }
      archive_state_ = std::move(state);
      archive_kept_.store(true, std::memory_order_release);
    });
    return archive_kept_.load(std::memory_order_acquire);
  }

  static std::vector<std::shared_ptr<ArchiveShard>>
  ArchiveShards(ArchiveState &state, const Sha1Digest &key) {
    std::vector<std::shared_ptr<ArchiveShard>> shards, closed;
    for (auto file : state.scache.archivedIn(state.ArchiveKey(key))) {
      std::shared_ptr<ArchiveShard> shard;
      {
        std::lock_guard lock(state.shards_lock);
        if (!state.archive_files.contains(file))
          continue;
        auto found = std::ranges::find(state.open_shards, file, [](auto &open) { return open->file; });
        if (found != state.open_shards.end()) {
          shard = std::move(*found);
          state.open_shards.erase(found);
        } else {
          shard = std::make_shared<ArchiveShard>(file);
        }
        state.open_shards.push_back(shard);
        for (size_t most = memory::Governing() ? kOpenShardsShort : kOpenShards; state.open_shards.size() > most;) {
          closed.push_back(std::move(state.open_shards.front()));
          state.open_shards.erase(state.open_shards.begin());
        }
      }
      std::call_once(shard->opened, [&] {
        auto pool = WMT::MakeAutoreleasePool();
        WMT::Reference<WMT::Error> error;
        auto path = state.ShardPath(file);
        shard->archive = state.mtl_device.newBinaryArchive(path.c_str(), error);
        if (shard->archive)
          return;
        WARN("D3D11 pipeline archive ", path, " cannot be read: ",
             error ? error.description().getUTF8String() : "unknown error");
      });
      if (shard->archive) {
        shards.push_back(std::move(shard));
      } else {
        std::lock_guard lock(state.shards_lock);
        state.archive_files.erase(file);
        auto found = std::ranges::find(state.open_shards, shard);
        if (found != state.open_shards.end()) {
          closed.push_back(std::move(*found));
          state.open_shards.erase(found);
        }
      }
    }
    return shards;
  }

  static bool
  TakeArchivePlace(ArchiveState &state) {
    if (state.places.fetch_add(1, std::memory_order_relaxed) < kMaxArchiveAdds)
      return true;
    LeaveArchivePlace(state);
    return false;
  }

  static void
  LeaveArchivePlace(ArchiveState &state) {
    state.places.fetch_sub(1, std::memory_order_relaxed);
  }

  static void
  ArchivePipeline(ArchiveState &state, WMT::Object pipeline, const Sha1Digest &key) {
    {
      std::lock_guard lock(state.mutex);
      state.adds.emplace_back(pipeline, key);
      if (state.adds.size() < kIdlePending)
        state.ready = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
      else
        state.ready = {};
    }
    state.changed.notify_one();
  }

  static void
  WriteArchive(std::shared_ptr<ArchiveState> state) {
    env::setThreadName("mullion-d3d11-archive");
    std::unique_lock lock(state->mutex);
    std::chrono::steady_clock::duration took{};
    WMT::Reference<WMT::BinaryArchive> adding;
    std::vector<Sha1Digest> keys;
    bool refused = false;
    for (;;) {
      state->changed.wait(lock, [&] { return state->closing || !state->adds.empty(); });
      if (state->detached.load(std::memory_order_acquire))
        return;
      if (!state->closing && state->adds.size() < kIdlePending) {
        auto now = std::chrono::steady_clock::now();
        if (now < state->ready) {
          state->changed.wait_for(lock, std::chrono::ceil<std::chrono::milliseconds>(state->ready - now));
          continue;
        }
      }
      while (!state->adds.empty() && keys.size() < kPipelinesPerArchive) {
        auto [pipeline, key] = std::move(state->adds.front());
        state->adds.pop_front();
        lock.unlock();
        {
          auto pool = WMT::MakeAutoreleasePool();
          WMT::Reference<WMT::Error> error;
          if (!adding && !refused)
            adding = state->mtl_device.newBinaryArchive(nullptr, error);
          if (adding && adding.add(pipeline))
            keys.push_back(key);
          pipeline = nullptr;
        }
        LeaveArchivePlace(*state);
        lock.lock();
        if (state->detached.load(std::memory_order_acquire))
          return;
      }
      auto idle = std::max<std::chrono::steady_clock::duration>(took, std::chrono::milliseconds(500));
      if (keys.empty()) {
        if (state->closing)
          return;
        continue;
      }
      if (keys.size() < kPipelinesPerArchive && !state->closing &&
          state->changed.wait_for(lock, idle, [&] { return state->closing || !state->adds.empty(); }))
        continue;
      if (state->detached.load(std::memory_order_acquire))
        return;
      bool last = state->closing && state->adds.empty();
      lock.unlock();
      auto start = std::chrono::steady_clock::now();
      if (adding) {
        auto pool = WMT::MakeAutoreleasePool();
        uint64_t file = ArchiveFileName();
        auto path = state->ShardPath(file);
        WMT::Reference<WMT::Error> error;
        if (!adding.serialize(path.c_str(), error)) {
          // Metal faulted writing the archive and holds its internal queue; leak the handle instead of hanging on release.
          ERR("Metal faulted writing D3D11 pipeline archive ", path, "; its ", keys.size(), " pipelines are not kept");
          adding.handle = NULL_OBJECT_HANDLE;
        } else if (error) {
          ERR("Failed to write D3D11 pipeline archive ", path, ": ", error.description().getUTF8String());
          refused = true;
        } else if (!state->detached.load(std::memory_order_acquire)) {
          {
            std::lock_guard shard_lock(state->shards_lock);
            state->archive_files.insert(file);
          }
          for (auto &key : keys)
            key = state->ArchiveKey(key);
          state->scache.setArchived(keys, file);
        }
        adding = nullptr;
      }
      keys.clear();
      took = std::chrono::steady_clock::now() - start;
      lock.lock();
      if (last || state->detached.load(std::memory_order_acquire))
        return;
    }
  }

  template <typename Info, typename Make>
  auto
  Archived(Info info, WMT::Reference<WMT::Error> &error, Make make, const Sha1Digest &pipeline) {
    auto pool = WMT::MakeAutoreleasePool();
    if (!KeepsArchive())
      return make(info, error);
    auto &state = *archive_state_;
    auto shards = ArchiveShards(state, pipeline);
    if (!shards.empty()) {
      std::vector<obj_handle_t> archives;
      archives.reserve(shards.size());
      for (auto &shard : shards)
        archives.push_back(shard->archive.handle);
      info.binary_archives_for_lookup.set(archives.data());
      info.num_binary_archives_for_lookup = static_cast<uint16_t>(archives.size());
      info.fail_on_binary_archive_miss = true;
      if (auto found = make(info, error))
        return found;
    }
    // Compiling a miss with binaryArchives still attached can make Metal double-release a binary entry at teardown.
    info.fail_on_binary_archive_miss = false;
    info.num_binary_archives_for_lookup = 0;
    info.binary_archives_for_lookup.set(nullptr);
    info.keep_for_binary_archive = shards.size() < ShaderCache::kMaxArchivedIn && TakeArchivePlace(state);
    error = {};
    if (!info.keep_for_binary_archive)
      return make(info, error);
    try {
      auto made = make(info, error);
      if (made)
        ArchivePipeline(state, made, pipeline);
      else
        LeaveArchivePlace(state);
      return made;
    } catch (...) {
      LeaveArchivePlace(state);
      throw;
    }
  }

  WMT::Reference<WMT::RenderPipelineState>
  NewRenderPipelineState(
      const WMTRenderPipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) override {
    return Archived(
        info, error,
        [this](const WMTRenderPipelineInfo &desc, WMT::Reference<WMT::Error> &err) {
          return device->GetMTLDevice().newRenderPipelineState(desc, err);
        },
        archive_key
    );
  }

  WMT::Reference<WMT::RenderPipelineState>
  NewMeshRenderPipelineState(
      const WMTMeshRenderPipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) override {
    if (!SupportsMeshBinaryArchive())
      return device->GetMTLDevice().newRenderPipelineState(info, error);
    return Archived(
        info, error,
        [this](const WMTMeshRenderPipelineInfo &desc, WMT::Reference<WMT::Error> &err) {
          return device->GetMTLDevice().newRenderPipelineState(desc, err);
        },
        archive_key
    );
  }

  WMT::Reference<WMT::ComputePipelineState>
  NewComputePipelineState(
      const WMTComputePipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) override {
    return Archived(
        info, error,
        [this](const WMTComputePipelineInfo &desc, WMT::Reference<WMT::Error> &err) {
          return device->GetMTLDevice().newComputePipelineState(desc, err);
        },
        archive_key
    );
  }

public:
  PipelineCache(MTLD3D11Device *pDevice) :
      scache_(ShaderCache::getInstance(pDevice->GetMullionDevice().metalVersion())),
      device(pDevice),
      metal_version_(pDevice->GetMullionDevice().metalVersion()),
      blend_states(pDevice),
      so_layouts(pDevice) {}

  ~PipelineCache() override {
    // Stop compiler workers first so no worker touches archive state while the writer shuts down.
    scheduler_.reset();
    if (archive_writer_.joinable() && archive_state_) {
      if (this_thread::isInModuleDetachment()) {
        {
          std::lock_guard lock(archive_state_->mutex);
          archive_state_->closing = true;
          archive_state_->detached.store(true, std::memory_order_release);
          archive_state_->adds.clear();
        }
        archive_state_->changed.notify_one();
        archive_writer_.detach();
      } else {
        {
          std::lock_guard lock(archive_state_->mutex);
          archive_state_->closing = true;
        }
        archive_state_->changed.notify_one();
        archive_writer_.join();
      }
    }
  }
};

std::unique_ptr<MTLD3D11PipelineCacheBase>
InitializePipelineCache(MTLD3D11Device *device) {
  return std::make_unique<PipelineCache>(device);
}

}; // namespace mullion
