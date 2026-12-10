#include "d3d11_pipeline_cache.hpp"
#include "airconv_public.h"
#include "d3d11_device.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_pipeline.hpp"
#include "mullion_shader_cache.hpp"
#include "mullion_stream_output.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "mullion_tasks.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include "sha1/sha1_util.hpp"
#include "thread.hpp"
#include "util_md5.hpp"
#include "../d3d10/d3d10_shader.hpp"
#include <optional>
#include "../d3d10/d3d10_input_layout.hpp"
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

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11InputLayout) ||
        riid == __uuidof(IMTLD3D11InputLayout)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) ||
        riid == __uuidof(ID3D10InputLayout)) {
      *ppvObject = ref(&d3d10);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11InputLayout), riid)) {
      WARN("D3D311InputLayout: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  ManagedInputLayout GetManagedInputLayout() override { return input_layout; }

private:
  ManagedInputLayout input_layout;
  MTLD3D10InputLayout d3d10;
};

template <> struct task_trait<ThreadpoolWork *> {
  ThreadpoolWork *run_task(ThreadpoolWork *task) {
    return task->RunThreadpoolWork();
  }
  bool get_done(ThreadpoolWork *task) { return task->GetIsDone(); }
  void set_done(ThreadpoolWork *task) { task->SetIsDone(true); }
};

/* MULLION_PREWARM=1: start compiling compute pipelines and vertex shader variants when the
 * game creates them (loading screens) rather than at first use. Ported from DXMT owfix patch 02. */
static inline bool PrewarmEnabled() {
  static const bool enabled = env::getEnvVar("MULLION_PREWARM") == "1";
  return enabled;
}

class PipelineCache : public MTLD3D11PipelineCacheBase {

  class CachedSM50Shader final : public Shader {
    PipelineCache *cache;
    // its conversion state (SM50Initialize), made of `bytecode_` when a variant is first converted and the bytecode
    // kept until then: a shader whose reflection and variants are stored is never parsed
    sm50_shader_t shader = nullptr;
    std::string bytecode_;
    mullion::mutex shader_mutex;
    Sha1Digest sha1_;
    ShaderReflection info_;
    std::unordered_map<ShaderVariant, std::unique_ptr<CompiledShader>> variants;
    // a pipeline asks for variants where it is made, and again where it is built
    mullion::mutex variants_mutex;

  public:
    // `shader_transferred`: its state, or null with the `bytecode` it is made of when first needed
    CachedSM50Shader(PipelineCache *cache, sm50_shader_t shader_transferred, std::string_view bytecode,
                     const Sha1Digest &hash, ShaderReflection &&info)
        : cache(cache), shader(shader_transferred), bytecode_(bytecode), sha1_(hash), info_(std::move(info)) {}

    ~CachedSM50Shader() {
      if (shader) {
        SM50Destroy(shader);
        shader = nullptr;
      }
    };

    CachedSM50Shader(CachedSM50Shader &&moved) = delete;
    CachedSM50Shader(const CachedSM50Shader &copy) = delete;

    virtual sm50_shader_t handle() {
      std::lock_guard<mullion::mutex> lock(shader_mutex);
      if (!shader && !bytecode_.empty()) {
        sm50_error_t err = nullptr;
        MTL_SHADER_REFLECTION reflection;
        if (SM50Initialize(bytecode_.data(), bytecode_.size(), &shader, &reflection, &err)) {
          ERR("Failed to initialize shader ", sha1_.string(), ": ", SM50GetErrorMessageString(err));
          SM50FreeError(err);
          shader = nullptr;
        }
        std::string().swap(bytecode_);
      }
      return shader;
    };
    virtual MTL_SHADER_REFLECTION &reflection() { return info_.reflection; }
    virtual MTL_SM50_SHADER_ARGUMENT *constant_buffers_info() {
      return info_.arguments.data();
    };
    virtual MTL_SM50_SHADER_ARGUMENT *arguments_info() {
      return info_.arguments.data() + info_.reflection.NumConstantBuffers;
    };
    virtual CompiledShader *get_shader(ShaderVariant variant) {
      std::lock_guard<mullion::mutex> lock(variants_mutex);
      auto c = variants.insert({variant, nullptr});
      if (c.second) {
        c.first->second = std::visit(
            [=, this](auto var) {
              return CreateVariantShader(cache->device, this, var);
            },
            variant);
        cache->scheduler_.submit(c.first->second.get());
      }
      return c.first->second.get();
    }
    virtual const Sha1Digest &sha1() { return sha1_; };

#ifdef MULLION_DEBUG
    void *bytecode;
    size_t bytecode_length;

    virtual void dump() {
      std::fstream dump_out;
      dump_out.open("shader_dump_" + sha1_.string() + ".cso",
                    std::ios::out | std::ios::binary);
      if (dump_out) {
        dump_out.write((char *)bytecode, bytecode_length);
      }
      dump_out.close();
      WARN("shader dumped to ./shader_dump_" + sha1_.string() + ".cso");
    }
#else
    virtual void dump() {}
#endif

    virtual WMT::Reference<WMT::DispatchData> find_cached_variant(Sha1Digest &variant_digest) final {
      auto reader = cache->scache_.getReader();
      if (reader)
        return reader.get(std::make_pair(sha1_, variant_digest));
      return {};
    };
    virtual void update_cached_variant(Sha1Digest &variant_digest, WMT::DispatchData data) final {
      auto writer = cache->scache_.getWriter();
      if (writer)
        writer.set(std::make_pair(sha1_, variant_digest), data);
    }
  };

  class CachedInputLayout final : public InputLayout {
  private:
  public:
    CachedInputLayout(
        std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> &&attributes,
        uint32_t input_slot_mask)
        : attributes_(std::move(attributes)), input_slot_mask_(input_slot_mask) {
      Sha1HashState h;
      h.update(input_slot_mask);
      h.update(attributes_.size());
      for (auto &el : attributes_) {
        h.update(el);
      }
      sha1_ = h.final();
    }

    virtual uint32_t input_slot_mask() final { return input_slot_mask_; }

    virtual uint32_t input_layout_element(
        MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC **ppElements) final {
      *ppElements = attributes_.data();
      return attributes_.size();
    }

    virtual Sha1Digest &sha1() final { return sha1_; }

    std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> attributes_;
    Sha1Digest sha1_;
    uint32_t input_slot_mask_;
  };

  ShaderCache& scache_;

  MTLD3D11Device *device;
  StateObjectCache<D3D11_BLEND_DESC1, IMTLD3D11BlendState> blend_states;

  std::unordered_map<MTL_INPUT_LAYOUT_DESC, std::unique_ptr<CachedInputLayout>> input_layouts;
  mullion::mutex mutex_ia_;

  StateObjectCache<MTL_STREAM_OUTPUT_DESC, IMTLD3D11StreamOutputLayout>
      so_layouts;
  mullion::mutex mutex_so_;

  std::unordered_map<Sha1Digest, std::unique_ptr<CachedSM50Shader>> shaders_;
  mullion::shared_mutex mutex_shares;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledGraphicsPipeline>> pipelines_;
  mullion::mutex mutex_;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledGeometryPipeline>> pipelines_gs_;
  mullion::mutex mutex_gs_;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledTessellationMeshPipeline>> pipelines_ts_;
  mullion::mutex mutex_ts_;

  std::unordered_map<ManagedShader, std::unique_ptr<MTLCompiledComputePipeline>> pipelines_cs_;
  mullion::mutex mutex_cs_;

  task_scheduler<ThreadpoolWork *> scheduler_;

  CachedSM50Shader *CreateShader(const void *pBytecode,
                                 uint32_t BytecodeLength) {
    auto sha1 = Sha1HashState::compute(pBytecode, BytecodeLength);
    {
      std::shared_lock<mullion::shared_mutex> lock(mutex_shares);
      auto result = shaders_.find(sha1);
      if (result != shaders_.end()) {
        return shaders_.at(sha1).get();
      }
    }
    // the reflection of a shader seen in an earlier process leaves its bytecode unparsed, until a variant of it has to
    // be converted
    ShaderReflection info;
    sm50_shader_t sm50 = nullptr;
    if (!scache_.getReflection(sha1, info)) {
      sm50_error_t err;
      MTL_SHADER_REFLECTION reflection;
      if (SM50Initialize(pBytecode, BytecodeLength, &sm50, &reflection, &err)) {
        ERR("Failed to initialize shader: ", SM50GetErrorMessageString(err));
        SM50FreeError(err);
        return nullptr;
      }
      info = ReadShaderReflection(sm50, reflection);
      scache_.setReflection(sha1, info);
    }
    auto shader = std::make_unique<CachedSM50Shader>(
        this, sm50, sm50 ? std::string_view() : std::string_view((const char *)pBytecode, BytecodeLength), sha1,
        std::move(info)
    );
    {
      std::unique_lock<mullion::shared_mutex> lock(mutex_shares);
      auto result = shaders_.find(sha1);
      if (result != shaders_.end()) {
        return shaders_.at(sha1).get();
      }
#ifdef MULLION_DEBUG
      shader->bytecode = malloc(BytecodeLength);
      shader->bytecode_length = BytecodeLength;
      memcpy(shader->bytecode, pBytecode, BytecodeLength);
#endif
      return shaders_.emplace(sha1, std::move(shader)).first->second.get();
    }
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

  virtual HRESULT AddVertexShader(const void *pBytecode,
                                  uint32_t BytecodeLength,
                                  ID3D11VertexShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D10_SB_VERTEX_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11VertexShader, MTLD3D10VertexShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddPixelShader(const void *pBytecode, uint32_t BytecodeLength,
                                 ID3D11PixelShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D10_SB_PIXEL_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    // SV_InnerCoverage needs conservative rasterization tier 3, which D3D11 here does not report
    // (ConservativeRasterizationTier): a shader the device cannot run is refused
    if (!managed_shader || managed_shader->reflection().PixelShader.InnerCoverage) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader = ref(new TShaderBase<ID3D11PixelShader, MTLD3D10PixelShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddHullShader(const void *pBytecode, uint32_t BytecodeLength,
                                ID3D11HullShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D11_SB_HULL_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader = ref(new TShaderBase<ID3D11HullShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddDomainShader(const void *pBytecode,
                                  uint32_t BytecodeLength,
                                  ID3D11DomainShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D11_SB_DOMAIN_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11DomainShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddGeometryShader(const void *pBytecode,
                                    uint32_t BytecodeLength,
                                    ID3D11GeometryShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D10_SB_GEOMETRY_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11GeometryShader, MTLD3D10GeometryShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddComputeShader(const void *pBytecode,
                                   uint32_t BytecodeLength,
                                   ID3D11ComputeShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D11_SB_COMPUTE_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11ComputeShader>(device, managed_shader));
    if (PrewarmEnabled()) {
      // A compute pipeline depends only on its shader: compile it now (usually on a
      // loading screen) instead of at the first Dispatch.
      MTLCompiledComputePipeline *pipeline;
      MTL_COMPUTE_PIPELINE_DESC desc{managed_shader};
      GetComputePipeline(&desc, &pipeline);
    }
    return S_OK;
  }

  HRESULT AddInputLayout(const void *pShaderBytecodeWithInputSignature,
                         const D3D11_INPUT_ELEMENT_DESC *pInputElementDesc,
                         UINT NumElements,
                         IMTLD3D11InputLayout **ppInputLayout, SIZE_T BytecodeLength) override {
    std::lock_guard<mullion::mutex> lock(mutex_ia_);
    std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> buffer(NumElements);
    uint32_t num_metal_ia_elements;
    HRESULT hr;
    if (FAILED(hr = ExtractMTLInputLayoutElements(
            device, pShaderBytecodeWithInputSignature, pInputElementDesc,
            NumElements, buffer.data(), &num_metal_ia_elements))) {
      return hr;
    }
    if (!ppInputLayout)
      return S_FALSE;
    buffer.resize(num_metal_ia_elements);
    auto it = input_layouts.find(buffer);
    if (it == input_layouts.end()) {
      uint32_t input_slot_mask = 0;
      for (auto &element : buffer) {
        input_slot_mask |= (1 << element.Slot);
      }
      auto layout = std::make_unique<CachedInputLayout>(std::vector(buffer), input_slot_mask);
      it = input_layouts.emplace(std::move(buffer), std::move(layout)).first;
    }
    *ppInputLayout = ref(new MTLD3D11InputLayout(device, it->second.get()));
    if (PrewarmEnabled() && BytecodeLength) {
      // The game passes the vertex shader's bytecode here: translate the variant that
      // ordinary draws will ask for (no GS, rasterization on, no clip distances) in the background.
      auto sha1 = Sha1HashState::compute(pShaderBytecodeWithInputSignature, BytecodeLength);
      std::shared_lock lock(mutex_shares);
      if (auto vs = shaders_.find(sha1); vs != shaders_.end())
        vs->second->get_shader(ShaderVariantVertex{it->second.get(), ~0u, false, false});
    }
    return hr;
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

  void GetGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                           MTLCompiledGraphicsPipeline **ppPipeline) override {
    std::lock_guard<mullion::mutex> lock(mutex_);

    if (auto iter = pipelines_.find(*pDesc); iter != pipelines_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    auto [iter, inserted] = pipelines_.insert({*pDesc, CreateGraphicsPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated graphics pipeline");
    } else {
      iter->second->description = &iter->first;
      scheduler_.submit(iter->second.get());
    }
    *ppPipeline = iter->second.get();
  }

  void GetGeometryPipeline(
      MTL_GRAPHICS_PIPELINE_DESC *pDesc,
      MTLCompiledGeometryPipeline **ppPipeline) override {
    std::lock_guard<mullion::mutex> lock(mutex_gs_);

    if (auto iter = pipelines_gs_.find(*pDesc); iter != pipelines_gs_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    auto [iter, inserted] = pipelines_gs_.insert({*pDesc, CreateGeometryPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated geometry pipeline");
    } else {
      iter->second->description = &iter->first;
      scheduler_.submit(iter->second.get());
    }
    *ppPipeline = iter->second.get();
  }

  void GetTessellationPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                   MTLCompiledTessellationMeshPipeline *
                                       *ppPipeline) override {
    std::lock_guard<mullion::mutex> lock(mutex_ts_);

    if (auto iter = pipelines_ts_.find(*pDesc); iter != pipelines_ts_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    auto [iter, inserted] = pipelines_ts_.insert({*pDesc, CreateTessellationMeshPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated tessellation pipeline");
    } else {
      iter->second->description = &iter->first;
      scheduler_.submit(iter->second.get());
    }
    *ppPipeline = iter->second.get();
  }

  void GetComputePipeline(MTL_COMPUTE_PIPELINE_DESC *pDesc,
                                  MTLCompiledComputePipeline **ppPipeline) override {
   std::lock_guard<mullion::mutex> lock(mutex_cs_);

    if (auto iter = pipelines_cs_.find(pDesc->ComputeShader); iter != pipelines_cs_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    auto [iter, inserted] = pipelines_cs_.insert({pDesc->ComputeShader, CreateComputePipeline(device, pDesc->ComputeShader)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated compute pipeline");
    } else {
      scheduler_.submit(iter->second.get());
    }
    *ppPipeline = iter->second.get();
  }

public:
  PipelineCache(MTLD3D11Device *pDevice) :
      scache_(ShaderCache::getInstance(pDevice->GetMullionDevice().metalVersion())),
      device(pDevice),
      blend_states(pDevice),
      so_layouts(pDevice) {};
};

std::unique_ptr<MTLD3D11PipelineCacheBase>
InitializePipelineCache(MTLD3D11Device *device) {
  return std::make_unique<PipelineCache>(device);
}

}; // namespace mullion