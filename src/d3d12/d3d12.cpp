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

#include "../mullion/mullion_router.hpp"
#include "d3d12.h"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "dxgi_interfaces.h"
#include "dxcore_interface.h"
#include "log/log.hpp"
#include "util_md5.hpp"
#include "DXBCParser/BlobContainer.h"
#include "util_string.hpp"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <optional>

// ID3D12SDKConfiguration (d3d12.idl), which include/native/directx/d3d12.h only forward-declares (mingw's d3d12.h,
// which some targets build with, defines it). "Sets the SDK version and the path to the Direct3D 12 runtime"
// (Microsoft Learn, ID3D12SDKConfiguration::SetSDKVersion); Agility SDK titles call it before creating a device.
#ifndef __ID3D12SDKConfiguration_INTERFACE_DEFINED__
#define __ID3D12SDKConfiguration_INTERFACE_DEFINED__
MIDL_INTERFACE("e9eb5314-33aa-42b2-a718-d77f58b1f1c7")
ID3D12SDKConfiguration : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE SetSDKVersion(UINT SDKVersion, LPCSTR SDKPath) = 0;
};
__CRT_UUID_DECL(ID3D12SDKConfiguration, 0xe9eb5314, 0x33aa, 0x42b2, 0xa7, 0x18, 0xd7, 0x7f, 0x58, 0xb1, 0xf1, 0xc7)
#endif

namespace mullion {

Logger Logger::s_instance("d3d12.log");

extern "C" HRESULT WINAPI
D3D12CreateDevice(IUnknown *pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void **ppDevice) {
  InitReturnPtr(ppDevice);

  if (!mullion::router::offered(
          mullion::router::Request{mullion::router::Api::D3D12, false, false, uint32_t(MinimumFeatureLevel)}))
    return E_NOINTERFACE;

  Com<IDXGIAdapter> dxgi_adapter = nullptr;
  Com<IDXGIFactory4> dxgi_factory = nullptr;
  Com<IMTLDXGIAdapter> dxgi_adapter_mtl = nullptr;

  if (MinimumFeatureLevel < D3D_FEATURE_LEVEL_11_0)
    return FAIL(E_INVALIDARG);

  HRESULT hr;

  if (!pAdapter) {
    hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgi_factory));

    if (FAILED(hr)) {
      ERR("D3D12CreateDevice: Failed to create a DXGI factory");
      return hr;
    }

    if (FAILED(hr = dxgi_factory->EnumAdapters(0, &dxgi_adapter))) {
      ERR("D3D12CreateDevice: No default adapter available");
      return hr;
    }
  } else {
    dxgi_adapter = com_cast<IDXGIAdapter>(pAdapter);
    if (!dxgi_adapter) {
      auto dxcore_adapter = com_cast<IDXCoreAdapter>(pAdapter);
      if (!dxcore_adapter)
        return FAIL(E_INVALIDARG);
      LUID luid;
      if (FAILED(hr = dxcore_adapter->GetProperty(DXCoreAdapterProperty::InstanceLuid, sizeof(luid), &luid)) ||
          FAILED(hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgi_factory))) ||
          FAILED(hr = dxgi_factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&dxgi_adapter))))
        return hr;
    }
  }

  if (FAILED(hr = dxgi_adapter->QueryInterface(IID_PPV_ARGS(&dxgi_adapter_mtl)))) {
    ERR("D3D12CreateDevice: Not a Mullion adapter");
    return hr;
  }

  return mullion::CreateD3D12Device(dxgi_adapter_mtl.ptr(), MinimumFeatureLevel, riid, ppDevice);
}

// D3D12Core.dll exports the Agility SDK version it implements, as Microsoft's redistributable and VKD3D-Proton's
// do: an application built with an Agility SDK stops at startup when the core its device comes from exports none
// (GTA V Enhanced, Agility SDK 611). 616 is the newest Agility SDK whose headline features this core reports:
// Shader Model 6.8 (1.613, CheckFeatureSupport D3D12_FEATURE_SHADER_MODEL) and Tier 4 tiled resources (1.616,
// D3D12_FEATURE_D3D12_OPTIONS). 618's shader cache control is E_NOTIMPL here and 619's Shader Model 6.9 is not
// reported, so neither is claimed
extern "C" __declspec(dllexport) const UINT D3D12SDKVersion = 616;

static const GUID CLSID_D3D12SDKConfiguration = {
    0x7cda6aca, 0xa03e, 0x49c8, {0x94, 0x58, 0x03, 0x34, 0xd2, 0x0e, 0x07, 0xce}};

// Mullion's d3d12.dll always loads its own d3d12core.dll, so there is no other runtime to select: any SDK
// version and path the application asks for is accepted, and its devices come from Mullion as before.
class SDKConfiguration final : public ComObject<ID3D12SDKConfiguration> {
public:
  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (!ppvObject)
      return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12SDKConfiguration)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    WARN("ID3D12SDKConfiguration: Unknown interface query ", str::format(riid));
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  SetSDKVersion(UINT SDKVersion, LPCSTR SDKPath) override {
    TRACE("ID3D12SDKConfiguration::SetSDKVersion: ", SDKVersion, " ", SDKPath ? SDKPath : "(null)");
    return S_OK;
  }
};

extern "C" HRESULT WINAPI
D3D12GetInterface(REFCLSID rcslid, REFIID iid, void **debug) {
  if (debug)
    *debug = nullptr;
  if (rcslid == CLSID_D3D12SDKConfiguration) {
    if (!debug)
      return E_POINTER;
    Com<ID3D12SDKConfiguration> config = new SDKConfiguration();
    return config->QueryInterface(iid, debug);
  }
  WARN("D3D12GetInterface: Unknown interface query ", mullion::str::format(iid));
  return E_NOINTERFACE;
}

extern "C" HRESULT WINAPI
D3D12GetDebugInterface(REFIID iid, void **debug) {
  if (debug)
    *debug = nullptr;
  WARN("D3D12GetDebugInterface: Unknown interface query ", mullion::str::format(iid));
  return E_NOINTERFACE;
}

static std::atomic<bool> experimental_shader_models;

bool
ExperimentalShaderModelsEnabled() {
  return experimental_shader_models;
}

// the SHA1s of the containers that held, by their own hash and size: once a container's hash is checked against its
// bytes it names them, so pipelines that share shaders hash each with SHA1 once in the process. every creation still
// checks the hash (Direct3D refuses a container whose bytes it does not match). a hash of one byte value 0, 1 or 2 is
// none (md5::checkDxbcHash) and tells containers apart by nothing, so theirs are hashed each time
using OwnHash = std::pair<decltype(md5::Digest::data), size_t>;
static mullion::shared_mutex known_lock;
struct KnownShader {
  Sha1Digest exact;
  std::unique_ptr<ShaderIdentity> normalized;
};
static std::map<OwnHash, KnownShader> known;

static std::optional<OwnHash>
Own(const void *container, size_t size) {
  OwnHash own{{}, size};
  auto &[hash, length] = own;
  if (!container || size < sizeof(uint32_t) + hash.size())
    return {};
  std::memcpy(hash.data(), static_cast<const uint8_t *>(container) + sizeof(uint32_t), hash.size());
  if (hash[0] <= 2 && std::ranges::all_of(hash, [&](uint8_t byte) { return byte == hash[0]; }))
    return {};
  return own;
}

// DXC's -Qembed_debug puts a second program in ILDB (DxilContainer.h, DFCC_ShaderDebugInfoDXIL).
// airconv reads DXIL. A source edit can change just ILDB, the container checksum, sizes and offsets.
// keep every other part, including HASH and unknown parts, in order. Only Metal uses this identity.
static std::optional<ShaderIdentity>
WithoutDebug(microsoft::CDXBCParser &parser, const void *code, size_t length) {
  using namespace microsoft;
  constexpr auto ildb = DXBCFourCC(MAKEFOURCC('I', 'L', 'D', 'B'));
  auto debug = parser.FindNextMatchingBlob(ildb);
  if (debug == DXBC_BLOB_NOT_FOUND || parser.FindNextMatchingBlob(ildb, debug + 1) != DXBC_BLOB_NOT_FOUND)
    return {};
  auto program = parser.FindNextMatchingBlob(DXBC_DXIL);
  if (program == DXBC_BLOB_NOT_FOUND || parser.FindNextMatchingBlob(DXBC_DXIL, program + 1) != DXBC_BLOB_NOT_FOUND)
    return {};
  auto last = parser.GetBlobCount() - 1;
  if (static_cast<const uint8_t *>(parser.GetBlob(last)) + parser.GetBlobSize(last) !=
      static_cast<const uint8_t *>(code) + length)
    return {};
  constexpr std::string_view domain = "d3d12 dxil";
  Sha1HashState h;
  h.update(domain.data(), domain.size());
  h.update(parser.GetBlobCount());
  for (UINT i = 0; i < parser.GetBlobCount(); ++i) {
    h.update(parser.GetBlobFourCC(i));
    if (i != debug) {
      auto size = parser.GetBlobSize(i);
      h.update(size);
      h.update(parser.GetBlob(i), size);
    }
  }
  return ShaderIdentity{length - parser.GetBlobSize(debug), h.final()};
}

static bool
ValidateContainer(const void *container, size_t size, const PipelineShader *stage) {
  microsoft::CDXBCParser parser;
  if (size > UINT32_MAX || FAILED(parser.ReadDXBC(container, size)))
    return false;
  auto hash = md5::checkDxbcHash(container, size);
  if (auto own = Own(container, size); hash == md5::DxbcHash::Holds && own) {
    {
      std::shared_lock lock(known_lock);
      if (known.contains(*own))
        return true;
    }
    KnownShader entry{stage ? stage->exact : Sha1HashState::compute(container, size)};
    // an embedded root signature can validate the container before the pipeline has a key.
    if (stage) {
      if (stage->metal.digest != stage->exact)
        entry.normalized = std::make_unique<ShaderIdentity>(stage->metal);
    } else if (auto id = WithoutDebug(parser, container, size)) {
      entry.normalized = std::make_unique<ShaderIdentity>(*id);
    }
    std::lock_guard lock(known_lock);
    known.emplace(*own, std::move(entry));
  }
  return hash == md5::DxbcHash::Holds || (hash == md5::DxbcHash::None && experimental_shader_models);
}

bool
ShaderContainerHolds(const void *container, size_t size) {
  return ValidateContainer(container, size, nullptr);
}

bool
ShaderContainerHolds(const PipelineShader &shader) {
  return ValidateContainer(shader.code.pShaderBytecode, shader.code.BytecodeLength, &shader);
}

// the bytes of a shader the SHA1 reads: a DXBC container's own size where it says less than the length it is given.
// a digest is taken before the container is checked (MTLD3D12PipelineState::Name, Lean), and the bytes past the
// container's end may not be the application's to read (a D3D12_SHADER_BYTECODE whose length overstates its
// container, which creation refuses after)
size_t
ShaderContainerLength(const void *code, size_t size) {
  struct {
    uint32_t fourcc;
    uint8_t hash[16];
    uint16_t major, minor;
    uint32_t container_size;
  } header;
  if (!code || size < sizeof(header))
    return size;
  std::memcpy(&header, code, sizeof(header));
  if (header.fourcc != microsoft::DXBC_FOURCC_NAME || header.container_size >= size)
    return size;
  return header.container_size;
}

Sha1Digest
ShaderDigest(const void *code, size_t size, ShaderIdentity *metal) {
  size = ShaderContainerLength(code, size);
  if (auto own = Own(code, size)) {
    std::shared_lock lock(known_lock);
    if (auto found = known.find(*own); found != known.end()) {
      auto &stored = found->second;
      if (metal)
        *metal = stored.normalized ? *stored.normalized : ShaderIdentity{size, stored.exact};
      return stored.exact;
    }
  }
  auto digest = Sha1HashState::compute(code, size);
  if (metal) {
    *metal = {size, digest};
    microsoft::CDXBCParser parser;
    if (size <= UINT32_MAX && SUCCEEDED(parser.ReadDXBC(code, size)))
      if (auto id = WithoutDebug(parser, code, size))
        *metal = *id;
  }
  return digest;
}

bool
ShaderFeaturesSupported(MTLD3D12Device *device, const void *container, size_t size) {
  // DxilConstants.h, ShaderFeatureInfo_AdvancedTextureOps and ShaderFeatureInfo_WriteableMSAATextures (SM 6.7)
  constexpr uint64_t AdvancedTextureOps = 0x20000000, WriteableMSAATextures = 0x40000000;
  microsoft::CDXBCParser parser;
  uint64_t flags = 0;
  if (FAILED(parser.ReadDXBC(container, size)))
    return false;
  auto part = parser.FindNextMatchingBlob((microsoft::DXBCFourCC)MAKEFOURCC('S', 'F', 'I', '0'));
  if (part != DXBC_BLOB_NOT_FOUND && parser.GetBlobSize(part) >= sizeof(flags))
    memcpy(&flags, parser.GetBlob(part), sizeof(flags));
  D3D12_FEATURE_DATA_D3D12_OPTIONS14 options14{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14, &options14, sizeof(options14));
  return !(flags & AdvancedTextureOps && !options14.AdvancedTextureOpsSupported) &&
         !(flags & WriteableMSAATextures && !options14.WriteableMSAATexturesSupported);
}

int
ShaderProgramType(const void *container, size_t size) {
  microsoft::CDXBCParser parser;
  if (FAILED(parser.ReadDXBC(container, size)))
    return -1;
  for (auto name : {microsoft::DXBC_DXIL, microsoft::DXBC_GenericShaderEx, microsoft::DXBC_GenericShader})
    if (auto part = parser.FindNextMatchingBlob(name);
        part != DXBC_BLOB_NOT_FOUND && parser.GetBlobSize(part) >= sizeof(uint32_t)) {
      uint32_t version;
      memcpy(&version, parser.GetBlob(part), sizeof(version));
      return version >> 16;
    }
  return -1;
}

// features outside the released API, asked for before a device is made and granted all or none
// (D3D12EnableExperimentalFeatures: "S_OK if successful", E_NOINTERFACE for a feature that is not known). the one
// that is here is experimental shader models, with which Direct3D takes shaders that carry no hash (INF-0004)
extern "C" HRESULT WINAPI
D3D12EnableExperimentalFeatures(UINT NumFeatures, const IID *pIIDs, void *pConfigurationStructs, UINT *pConfigurationStructSizes) {
  static const GUID shader_models = {0x76f5573e, 0xf13a, 0x40f5, {0xb2, 0x97, 0x81, 0xce, 0x9e, 0x18, 0x93, 0x3f}};
  if (!NumFeatures) {
    experimental_shader_models = false;
    return S_OK;
  }
  if (!pIIDs)
    return FAIL(E_INVALIDARG);
  if (!std::all_of(pIIDs, pIIDs + NumFeatures, [](REFIID iid) { return iid == shader_models; }))
    return E_NOINTERFACE;
  experimental_shader_models = true;
  return S_OK;
}

BOOL WINAPI
DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);
  return TRUE;
}

} // namespace mullion
