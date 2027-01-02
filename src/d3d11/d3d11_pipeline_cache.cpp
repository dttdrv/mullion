#include "d3d11_pipeline_cache.hpp"
#include "airconv_public.h"
#include "d3d11_device.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_pipeline.hpp"
#include "mullion_input_layout.hpp"
#include "mullion_shader_cache.hpp"
#include "mullion_stream_output.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "log/log.hpp"
#include "sha1/sha1_util.hpp"
#include "thread.hpp"
#include "util_md5.hpp"
#include "../d3d10/d3d10_shader.hpp"
#include <optional>
#include "../d3d10/d3d10_input_layout.hpp"
#include <atomic>
#include <cstring>
#include <shared_mutex>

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

  template <typename Key, typename Product, typename Mutex = mullion::mutex> struct Compiles {
    std::unordered_map<Key, std::unique_ptr<Product>> made;
    Mutex mutex;

    Product *
    Get(const Key &key, auto create, CompileJob::Priority priority = CompileJob::Priority::Normal) {
      std::lock_guard lock(mutex);
      auto [it, added] = made.try_emplace(key);
      if (added) {
        // a graphics pipeline borrows the key in the map for its whole lifetime
        try {
          it->second = create(it->first);
        } catch (...) {
          made.erase(it);
          throw;
        }
        CompileJob::Queue(it->second->compile.job, priority);
      }
      return it->second.get();
    }
  };

  class CachedSM50Shader final : public Shader {
    PipelineCache *cache;
    std::atomic<bool> needs_parse_{!source_.parsed};
    Sha1Digest sha1_;
    Compiles<ShaderVariant, CompiledShader, CpuMutex> variants;

  public:
    CachedSM50Shader(PipelineCache *cache, ShaderSource &&source, const Sha1Digest &hash, ShaderReflection &&info)
        : Shader(std::move(info), std::move(source)), cache(cache), sha1_(hash) {}

    sm50_shader_t handle() final {
      if (needs_parse_.load(std::memory_order_acquire)) {
        // compiler workers share this shader. wait on its native lock, outside Wine's per-thread alert queue.
        std::lock_guard lock(variants.mutex);
        if (!needs_parse_.load(std::memory_order_relaxed))
          return source_.parsed;
        SM50Error err;
        MTL_SHADER_REFLECTION reflection;
        if (SM50Initialize(source_.bytes.data(), source_.bytes.size(), &source_.parsed, &reflection, &err))
          ERR("Failed to initialize shader ", sha1_.string(), ": ", SM50GetErrorMessageString(err));
#ifndef MULLION_DEBUG
        std::string().swap(source_.bytes);
#endif
        needs_parse_.store(false, std::memory_order_release);
      }
      return source_.parsed;
    }

    virtual CompiledShader *get_shader(ShaderVariant variant) {
      return variants.Get(variant, [this](const ShaderVariant &key) {
        return std::visit([this](auto var) { return CreateVariantShader(cache->device, this, var); }, key);
      });
    }
    virtual const Sha1Digest &sha1() { return sha1_; };

    void
    EndCompiles(auto end) {
      for (auto &[_, compiled] : variants.made)
        ((*compiled->compile.job).*end)();
    }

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
  StateObjectCache<D3D11_BLEND_DESC1, IMTLD3D11BlendState> blend_states;

  // the key owns its layout's elements. entries survive rehash and live until device teardown.
  std::unordered_map<MTL_INPUT_LAYOUT_DESC, InputLayout> input_layouts;
  mullion::mutex mutex_ia_;

  StateObjectCache<MTL_STREAM_OUTPUT_DESC, IMTLD3D11StreamOutputLayout>
      so_layouts;
  mullion::mutex mutex_so_;

  std::unordered_map<Sha1Digest, std::unique_ptr<CachedSM50Shader>> shaders_;
  mullion::shared_mutex mutex_shares;

  Compiles<MTL_GRAPHICS_PIPELINE_DESC, MTLCompiledGraphicsPipeline> graphics_;
  Compiles<ManagedShader, MTLCompiledComputePipeline> compute_;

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

  MTLCompiledGraphicsPipeline *
  GraphicsPipeline(const MTL_GRAPHICS_PIPELINE_DESC &desc) override {
    return graphics_.Get(
        desc, [this](const auto &key) { return std::make_unique<MTLCompiledGraphicsPipeline>(device, key); },
        CompileJob::Priority::Draw
    );
  }

  MTLCompiledComputePipeline *
  ComputePipeline(ManagedShader shader) override {
    return compute_.Get(shader, [this](auto key) { return std::make_unique<MTLCompiledComputePipeline>(device, key); });
  }

public:
  PipelineCache(MTLD3D11Device *pDevice) :
      scache_(ShaderCache::getInstance()),
      device(pDevice),
      blend_states(pDevice),
      so_layouts(pDevice) {};

  // what has not begun never does, and what has is waited for: a pipeline's compile reads its shaders, and a shader's
  // conversion the shaders it links with
  ~PipelineCache() {
    auto drop = [](auto &pipelines) {
      for (auto &[_, pipeline] : pipelines.made)
        pipeline->compile.job->Drop();
    };
    drop(graphics_);
    drop(compute_);
    graphics_.made.clear();
    compute_.made.clear();
    for (auto &[_, shader] : shaders_)
      shader->EndCompiles(&CompileJob::Drop);
    for (auto &[_, shader] : shaders_)
      shader->EndCompiles(&CompileJob::Cancel);
  }
};

std::unique_ptr<MTLD3D11PipelineCacheBase>
InitializePipelineCache(MTLD3D11Device *device) {
  return std::make_unique<PipelineCache>(device);
}

}; // namespace mullion
