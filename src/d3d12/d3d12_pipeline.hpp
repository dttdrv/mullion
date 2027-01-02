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
#include "airconv_public.h"
#include "Metal.hpp"
#include "d3d12.h"
#include "d3d12_device_child.hpp"
#include "../d3d10/d3d10_blob.hpp"
#include <cstring>
#include <functional>
#include <initializer_list>

namespace mullion {

class MTLD3D12Device;
class MTLD3D12PipelineState;

// whether this thread makes a specialized pipeline (MTLD3D12PipelineState::ObserveConstants)
bool Specializing();

// what others keep past the application's last reference, which is what retains the device for it: a pipeline, by its
// library (test_pipeline_library), and a root signature, by its pipelines
template <typename Base> class MTLD3D12PipelineObject : public MTLD3D12Object<ComObject<Base, ID3DDestructionNotifier>> {
protected:
  MTLD3D12Device *device_;
  // made by the pipeline replay or a specialization, which no application reference reaches: it holds the device
  // privately
  const bool internal_;

public:
  MTLD3D12PipelineObject(MTLD3D12Device *device) : device_(device), internal_(replay::Replaying() || Specializing()) {}

  ULONG STDMETHODCALLTYPE
  AddRef() override {
    auto count = ComObject<Base, ID3DDestructionNotifier>::AddRef();
    if (count == 1) {
      if (internal_)
        device_->AddRefPrivate();
      else
        device_->AddRef();
    }
    return count;
  }

  ULONG STDMETHODCALLTYPE
  Release() override {
    auto device = device_;
    bool internal = internal_;
    auto count = ComObject<Base, ID3DDestructionNotifier>::Release();
    if (!count) {
      if (internal)
        device->ReleasePrivate();
      else
        device->Release();
    }
    return count;
  }

  HRESULT STDMETHODCALLTYPE
  GetDevice(REFIID iid, void **device) override {
    return device_->QueryInterface(iid, device);
  }
};

struct FunctionShader {
  D3D12_SHADER_BYTECODE code;
  const ShaderIdentity &id;

  FunctionShader(const PipelineShader &stage) : code(stage.code), id(stage.metal) {}
  FunctionShader(D3D12_SHADER_BYTECODE code, const ShaderIdentity &id) : code(code), id(id) {}
};

struct ComputePipelineKey {
  Sha1Digest pipeline;
  PipelineShader cs;
};

HRESULT
PipelineKey(const D3D12_COMPUTE_PIPELINE_STATE_DESC &Desc, Sha1Digest &Key, ComputePipelineKey *metal = nullptr);
HRESULT PipelineKey(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC &Desc, Sha1Digest &Key, bool DepthBounds = false,
    D3D12_SHADER_BYTECODE AS = {}, D3D12_SHADER_BYTECODE MS = {},
    const D3D12_DEPTH_STENCIL_DESC2 *DepthStencil2 = nullptr, const D3D12_VIEW_INSTANCING_DESC *Views = nullptr
);
HRESULT CreatePipelineLibrary(MTLD3D12Device *Device, const void *Blob, SIZE_T Size, REFIID Iid, void **Library);

// `root_signature`: the one its SM50_SHADER_ROOT_SIGNATURE arguments are of
WMT::Reference<WMT::Function> CompileFunction(
    MTLD3D12Device *device, MTLD3D12PipelineState *pipeline, MTLD3D12RootSignature *root_signature,
    std::initializer_list<FunctionShader> shaders, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, const char *name,
    const std::function<int(SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *)>
        &compile
);

struct PipelineStateStream {
  D3D12_COMPUTE_PIPELINE_STATE_DESC desc_cs{};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc_graphics{};
  D3D12_SHADER_BYTECODE desc_as{}, desc_ms{};
  bool depth_bounds = false;
  std::optional<D3D12_DEPTH_STENCIL_DESC2> depth_stencil2;
  D3D12_VIEW_INSTANCING_DESC views{};

  HRESULT Parse(const D3D12_PIPELINE_STATE_STREAM_DESC *desc);
  HRESULT Key(Sha1Digest &key) const;
  HRESULT
  Create(MTLD3D12Device *device, REFIID iid, void **pipeline, const PipelineShaderCache *cached = nullptr) const;
};

struct SamplerVariant {
  uint32_t left_out;
  Sha1Digest key;
};
SamplerVariant ChooseSamplerVariant(MTLD3D12Device *device, const Sha1Digest &pipeline, uint32_t unused,
                                    bool specialize = false);

// return the omissions for this binary. keep the description only if a draw or dispatch can vary it.
uint32_t Lean(MTLD3D12PipelineState &pso, const Sha1Digest &metal, MTLD3D12Device *device,
              const PipelineStateStream &stream, const MTLD3D12RootSignature &signature);

// d3d12_pipeline_replay.cpp: what a pipeline is made of, written to the shader cache, and
// the pipelines a program made in earlier runs, made again on background threads when its first device is created
namespace replay {
void Record(MTLD3D12Device *device, const PipelineStateStream &stream, const Sha1Digest &key,
            std::initializer_list<const PipelineShader *> stages);
void Prebuild(MTLD3D12Device *device);
} // namespace replay

// a shader's conversion state (SM50Initialize). a pipeline reads a shader's reflection from the shader cache where
// one is stored (MTLD3D12PipelineState::InitializeShader), and the state is made when a conversion first asks for
// it: a pipeline whose functions are stored too never has its bytecode parsed. used by one thread at a time
class SM50Shader {
  sm50_shader_t sm50_shader_{};

public:
  sm50_shader_t *
  operator&() {
    return &sm50_shader_;
  }

  // the state of `code` in `shader`, null for no bytecode. false when the bytecode cannot be initialized, with what
  // is wrong with it in `error`
  bool
  Get(D3D12_SHADER_BYTECODE code, sm50_shader_t &shader, sm50_error_t *error) {
    if (!sm50_shader_ && code.pShaderBytecode) {
      MTL_SHADER_REFLECTION reflection;
      sm50_shader_t initialized{};
      if (SM50Initialize(code.pShaderBytecode, code.BytecodeLength, &initialized, &reflection, error))
        return false;
      sm50_shader_ = initialized;
    }
    shader = sm50_shader_;
    return true;
  }

  sm50_shader_t
  Release() {
    auto shader = sm50_shader_;
    sm50_shader_ = nullptr;
    return shader;
  }

  ~SM50Shader() {
    if (sm50_shader_)
      SM50Destroy(sm50_shader_);
  }
};

// a pipeline's cached blob (ID3D12PipelineState::GetCachedBlob, D3D12_CACHED_PIPELINE_STATE). what makes a pipeline
// quick to create again is kept by the shader cache and by Metal's, by the shaders themselves, so a blob carries
// only the header, AIRCONV_VERSION, and pipeline key: a blob from another driver or an older build is rejected with
// D3D12_ERROR_DRIVER_VERSION_MISMATCH so the application rebuilds it, and this build's blob of another pipeline with
// E_INVALIDARG, as native drivers and vkd3d-proton answer a description that does not match its cached state
inline constexpr char kCachedPipeline[] = "Mullion pipeline 2";

struct CachedPipelineHeader {
  char magic[sizeof(kCachedPipeline)];
  uint32_t version;
  Sha1Digest key;
};

inline HRESULT
GetCachedPipelineBlob(const Sha1Digest &key, ID3DBlob **ppBlob) {
  if (!ppBlob)
    return E_INVALIDARG;
  HRESULT hr = CreateBlobFromMalloc(sizeof(CachedPipelineHeader), ppBlob);
  if (SUCCEEDED(hr)) {
    CachedPipelineHeader header{};
    memcpy(header.magic, kCachedPipeline, sizeof(kCachedPipeline));
    header.version = AIRCONV_VERSION;
    header.key = key;
    memcpy((*ppBlob)->GetBufferPointer(), &header, sizeof(header));
  }
  return hr;
}

inline HRESULT
CheckCachedPipeline(const D3D12_CACHED_PIPELINE_STATE &Cached, const Sha1Digest &expected_key) {
  if (!Cached.CachedBlobSizeInBytes)
    return S_OK;
  if (!Cached.pCachedBlob)
    return E_INVALIDARG;
  if (Cached.CachedBlobSizeInBytes != sizeof(CachedPipelineHeader))
    return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
  CachedPipelineHeader header{};
  memcpy(&header, Cached.pCachedBlob, sizeof(header));
  if (memcmp(header.magic, kCachedPipeline, sizeof(kCachedPipeline)) != 0 || header.version != AIRCONV_VERSION)
    return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
  if (header.key != expected_key)
    return E_INVALIDARG;
  return S_OK;
}

} // namespace mullion
