// D3D10 bindings do not own public references: releasing the last reference unbinds the object.
// https://learn.microsoft.com/en-us/windows/win32/direct3d10/d3d10-graphics-programming-guide-api-features-reference-counting
// Wine's test_state_refcounting records the native exception for rasterizer states: they remain bound.
// https://github.com/wine-mirror/wine/blob/8a811cf4fb63be99ade61570e817cd307a9dbf5c/dlls/d3d10core/tests/d3d10core.c#L8980
// Exercise the observed sampler, SRV, RTV and predicate cases, without extending them to other child types.
// Releasing through QueryInterface(IUnknown) reaches the same public reference count and must unbind too.
#include "../d3d11/d3d11_test.hpp"
#include <d3d10_1.h>
#include <array>

int
main() {
  auto create = reinterpret_cast<decltype(&D3D10CreateDevice1)>(
      GetProcAddress(LoadLibraryA("d3d10_1.dll"), "D3D10CreateDevice1")
  );
  if (!expect(create != nullptr, "D3D10CreateDevice1 is unavailable"))
    return verdict();
  struct Stage {
    const char *name;
    decltype(&ID3D10Device::VSSetSamplers) set_sampler;
    decltype(&ID3D10Device::VSGetSamplers) get_sampler;
    decltype(&ID3D10Device::VSSetShaderResources) set_srv;
    decltype(&ID3D10Device::VSGetShaderResources) get_srv;
  };
  const Stage stages[] = {
      {"VS", &ID3D10Device::VSSetSamplers, &ID3D10Device::VSGetSamplers, &ID3D10Device::VSSetShaderResources,
       &ID3D10Device::VSGetShaderResources},
      {"GS", &ID3D10Device::GSSetSamplers, &ID3D10Device::GSGetSamplers, &ID3D10Device::GSSetShaderResources,
       &ID3D10Device::GSGetShaderResources},
      {"PS", &ID3D10Device::PSSetSamplers, &ID3D10Device::PSGetSamplers, &ID3D10Device::PSSetShaderResources,
       &ID3D10Device::PSGetShaderResources}
  };
  for (bool via_unknown : {false, true}) {
    auto final_release = [&](auto &object) -> ULONG {
      if (!via_unknown)
        return object.Detach()->Release();
      ComPtr<IUnknown> unknown;
      if (!expect(SUCCEEDED(object.As(&unknown)), "QueryInterface(IUnknown) failed"))
        return ~ULONG(0);
      object.Reset();
      return unknown.Detach()->Release();
    };
    for (auto level : {D3D10_FEATURE_LEVEL_10_0, D3D10_FEATURE_LEVEL_10_1}) {
      printf("feature level %#x, final Release through %s\n", level, via_unknown ? "IUnknown" : "D3D10");
      ComPtr<ID3D10Device1> device;
      CHECK(create(nullptr, D3D10_DRIVER_TYPE_HARDWARE, nullptr, 0, level, D3D10_1_SDK_VERSION, &device));

      D3D10_SAMPLER_DESC sampler_desc{};
      sampler_desc.Filter = D3D10_FILTER_MIN_MAG_MIP_POINT;
      sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW = D3D10_TEXTURE_ADDRESS_CLAMP;
      sampler_desc.ComparisonFunc = D3D10_COMPARISON_NEVER;
      sampler_desc.MaxLOD = D3D10_FLOAT32_MAX;
      ComPtr<ID3D10SamplerState> sampler, other_sampler;
      CHECK(device->CreateSamplerState(&sampler_desc, &sampler));
      sampler_desc.AddressU = D3D10_TEXTURE_ADDRESS_WRAP;
      CHECK(device->CreateSamplerState(&sampler_desc, &other_sampler));
      std::array<ID3D10SamplerState *, D3D10_COMMONSHADER_SAMPLER_SLOT_COUNT> samplers{};
      samplers.front() = samplers.back() = sampler.Get();
      samplers[7] = other_sampler.Get();
      for (auto &stage : stages)
        (device.Get()->*stage.set_sampler)(0, samplers.size(), samplers.data());
      expect(sampler->AddRef() == 2, "sampler binding holds a public reference");
      expect(sampler->Release() == 1, "sampler non-final Release");
      auto check_samplers = [&](bool released) {
        for (auto &stage : stages) {
          decltype(samplers) got{};
          (device.Get()->*stage.get_sampler)(0, got.size(), got.data());
          for (size_t slot = 0; slot < got.size(); ++slot) {
            auto expected = released && (slot == 0 || slot == got.size() - 1) ? nullptr : samplers[slot];
            expect(
                got[slot] == expected, "%s sampler %zu after %s Release", stage.name, slot,
                released ? "final" : "non-final"
            );
            if (got[slot])
              got[slot]->Release();
          }
        }
      };
      check_samplers(false);
      expect(final_release(sampler) == 0, "sampler final Release");
      check_samplers(true);
      device->ClearState();

      D3D10_TEXTURE2D_DESC texture_desc{
          4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D10_USAGE_DEFAULT, D3D10_BIND_SHADER_RESOURCE
      };
      ComPtr<ID3D10Texture2D> texture;
      ComPtr<ID3D10ShaderResourceView> srv, other_srv;
      CHECK(device->CreateTexture2D(&texture_desc, nullptr, &texture));
      CHECK(device->CreateShaderResourceView(texture.Get(), nullptr, &srv));
      CHECK(device->CreateShaderResourceView(texture.Get(), nullptr, &other_srv));
      std::array<ID3D10ShaderResourceView *, D3D10_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> srvs{};
      for (auto slot : {0, 63, 64, 127})
        srvs[slot] = srv.Get();
      srvs[7] = other_srv.Get();
      for (auto &stage : stages)
        (device.Get()->*stage.set_srv)(0, srvs.size(), srvs.data());
      expect(srv->AddRef() == 2, "SRV binding holds a public reference");
      expect(srv->Release() == 1, "SRV non-final Release");
      auto check_srvs = [&](bool released) {
        for (auto &stage : stages) {
          decltype(srvs) got{};
          (device.Get()->*stage.get_srv)(0, got.size(), got.data());
          for (size_t slot = 0; slot < got.size(); ++slot) {
            auto expected = released && slot != 7 ? nullptr : srvs[slot];
            expect(
                got[slot] == expected, "%s SRV %zu after %s Release", stage.name, slot, released ? "final" : "non-final"
            );
            if (got[slot])
              got[slot]->Release();
          }
        }
      };
      check_srvs(false);
      expect(final_release(srv) == 0, "SRV final Release");
      check_srvs(true);
      device->ClearState();

      texture_desc.BindFlags = D3D10_BIND_RENDER_TARGET;
      ComPtr<ID3D10RenderTargetView> rtv, other_rtv;
      CHECK(device->CreateTexture2D(&texture_desc, nullptr, &texture));
      CHECK(device->CreateRenderTargetView(texture.Get(), nullptr, &rtv));
      CHECK(device->CreateTexture2D(&texture_desc, nullptr, &texture));
      CHECK(device->CreateRenderTargetView(texture.Get(), nullptr, &other_rtv));
      std::array<ID3D10RenderTargetView *, D3D10_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
      targets.front() = other_rtv.Get();
      targets.back() = rtv.Get();
      device->OMSetRenderTargets(targets.size(), targets.data(), nullptr);
      expect(rtv->AddRef() == 2, "RTV binding holds a public reference");
      expect(rtv->Release() == 1, "RTV non-final Release");
      for (bool released : {false, true}) {
        if (released)
          expect(final_release(rtv) == 0, "RTV final Release");
        decltype(targets) got{};
        device->OMGetRenderTargets(got.size(), got.data(), nullptr);
        for (size_t slot = 0; slot < got.size(); ++slot) {
          auto expected = released && slot == got.size() - 1 ? nullptr : targets[slot];
          expect(got[slot] == expected, "RTV %zu after %s Release", slot, released ? "final" : "non-final");
          if (got[slot])
            got[slot]->Release();
        }
      }
      device->ClearState();

      D3D10_QUERY_DESC predicate_desc{D3D10_QUERY_OCCLUSION_PREDICATE, 0};
      ComPtr<ID3D10Predicate> predicate;
      CHECK(device->CreatePredicate(&predicate_desc, &predicate));
      device->SetPredication(predicate.Get(), TRUE);
      expect(predicate->AddRef() == 2, "predicate binding holds a public reference");
      expect(predicate->Release() == 1, "predicate non-final Release");
      for (bool released : {false, true}) {
        auto expected = released ? nullptr : predicate.Get();
        if (released)
          expect(final_release(predicate) == 0, "predicate final Release");
        ComPtr<ID3D10Predicate> got;
        device->GetPredication(&got, nullptr);
        expect(got.Get() == expected, "predicate after %s Release", released ? "final" : "non-final");
      }
      device->ClearState();

      D3D10_RASTERIZER_DESC rasterizer_desc{};
      rasterizer_desc.FillMode = D3D10_FILL_SOLID;
      rasterizer_desc.CullMode = D3D10_CULL_BACK;
      rasterizer_desc.DepthClipEnable = TRUE;
      ComPtr<ID3D10RasterizerState> rasterizer, got_rasterizer;
      CHECK(device->CreateRasterizerState(&rasterizer_desc, &rasterizer));
      device->RSSetState(rasterizer.Get());
      auto expected = rasterizer.Get();
      expect(final_release(rasterizer) == 0, "rasterizer final Release");
      device->RSGetState(&got_rasterizer);
      expect(got_rasterizer.Get() == expected, "rasterizer final Release unbound the state");
      got_rasterizer.Reset();
      device->ClearState();

      // The child's public reference can be the last owner of its device while the binding is cleared.
      ComPtr<ID3D10Device1> child_owned_device;
      ComPtr<ID3D10SamplerState> last_child;
      CHECK(create(nullptr, D3D10_DRIVER_TYPE_HARDWARE, nullptr, 0, level, D3D10_1_SDK_VERSION, &child_owned_device));
      CHECK(child_owned_device->CreateSamplerState(&sampler_desc, &last_child));
      child_owned_device->PSSetSamplers(0, 1, last_child.GetAddressOf());
      child_owned_device.Reset();
      expect(final_release(last_child) == 0, "last child Release after releasing the device");
    }
  }
  return verdict();
}
