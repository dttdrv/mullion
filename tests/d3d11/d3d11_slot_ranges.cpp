// contract: a slot range past the slots there are is outside the API (Microsoft Learn gives each count as ranging
// "from 0 to <slot count> - StartSlot") and must stay harmless; what Windows does with one is not recorded. Mullion
// takes wined3d's rules at Direct3D's slot counts (wined3d's own are 15 constant buffers and 8 UAVs): a stage's
// constant buffer, shader resource, sampler or UAV range that does not fit is dropped whole (wined3d_bound_range), a
// vertex buffer range keeps the slots that fit (wined3d_device_context_set_stream_sources),
// more render targets than D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT are cut to those, and a get answers the slots past
// the end with null (Wine and DXVK), writing the entries it is asked for and no more. a draw through a cut render
// target list writes the targets kept and not the one cut.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-vssetsamplers
#include "d3d11_test.hpp"
#include <algorithm>
#include <limits>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
struct O {
  float4 t0 : SV_Target0; float4 t1 : SV_Target1; float4 t2 : SV_Target2; float4 t3 : SV_Target3;
  float4 t4 : SV_Target4; float4 t5 : SV_Target5; float4 t6 : SV_Target6; float4 t7 : SV_Target7;
};
O ps() {
  O o;
  o.t0 = 1 / 255.0; o.t1 = 2 / 255.0; o.t2 = 3 / 255.0; o.t3 = 4 / 255.0;
  o.t4 = 5 / 255.0; o.t5 = 6 / 255.0; o.t6 = 7 / 255.0; o.t7 = 8 / 255.0;
  return o;
}
)hlsl";

int
main() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
  CHECK(D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context
  ));
  auto vs_code = compile(hlsl, "vs", "vs_5_0"), ps_code = compile(hlsl, "ps", "ps_5_0");
  if (!expect(vs_code && ps_code, "HLSL did not compile"))
    return verdict();

  auto cb = buffer(device.Get(), 256, D3D11_BIND_CONSTANT_BUFFER);
  auto vertices = buffer(device.Get(), 256, D3D11_BIND_VERTEX_BUFFER);
  D3D11_BUFFER_DESC uav_desc{256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE};
  ComPtr<ID3D11Buffer> uav_buffer;
  CHECK(device->CreateBuffer(&uav_desc, nullptr, &uav_buffer));
  D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{DXGI_FORMAT_R32_UINT, D3D11_SRV_DIMENSION_BUFFER};
  srv_desc.Buffer.NumElements = 64;
  D3D11_UNORDERED_ACCESS_VIEW_DESC uav_view_desc{DXGI_FORMAT_R32_UINT, D3D11_UAV_DIMENSION_BUFFER};
  uav_view_desc.Buffer.NumElements = 64;
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11UnorderedAccessView> uav;
  CHECK(device->CreateShaderResourceView(uav_buffer.Get(), &srv_desc, &srv));
  CHECK(device->CreateUnorderedAccessView(uav_buffer.Get(), &uav_view_desc, &uav));
  D3D11_SAMPLER_DESC sampler_desc{
      D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP,
      D3D11_TEXTURE_ADDRESS_CLAMP
  };
  sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
  ComPtr<ID3D11SamplerState> sampler;
  CHECK(device->CreateSamplerState(&sampler_desc, &sampler));

  const UINT last = std::numeric_limits<UINT>::max();
  // binds `object` at slot 0, then sets ranges across the end, which keep their last slot's `object` where a range
  // `clamps`, and from the last UINT; gets past the end after
  auto ranges = [&](const char *name, auto object, UINT limit, auto set, auto get, bool clamps = false) {
    using Pointer = decltype(object);
    step("%s: ranges past its %u slots", name, limit);
    std::vector<Pointer> none(limit, nullptr), pair{object, nullptr};
    set(0, limit, none.data());
    set(0, 1, &object);
    set(limit - 1, 2, pair.data());
    set(last, 2, pair.data());
    const auto canary = reinterpret_cast<Pointer>(uintptr_t(0x5a5a5a50));
    std::vector<Pointer> got(4 * limit + 1, canary);
    get(0, 4 * limit, got.data());
    for (UINT slot = 0; slot < 4 * limit; slot++) {
      const bool bound = !slot || (clamps && slot == limit - 1);
      expect(got[slot] == (bound ? object : nullptr), "%s: a get of %u slots answered slot %u", name, 4 * limit, slot);
      if (got[slot] && got[slot] != canary)
        got[slot]->Release();
    }
    expect(got[4 * limit] == canary, "%s: a get of %u slots wrote past them", name, 4 * limit);
    std::fill(got.begin(), got.end(), canary);
    get(last, 2, got.data());
    expect(!got[0] && !got[1], "%s: a get from the last UINT answered a bound slot", name);
    for (UINT slot = 0; slot < 2; slot++)
      if (got[slot] && got[slot] != canary)
        got[slot]->Release();
    expect(got[2] == canary, "%s: a get from the last UINT wrote past its two entries", name);
    set(0, limit, none.data());
  };

  using C = ID3D11DeviceContext;
  struct Stage {
    const char *name;
    decltype(&C::VSSetConstantBuffers) set_cb;
    decltype(&C::VSGetConstantBuffers) get_cb;
    decltype(&C::VSSetShaderResources) set_srv;
    decltype(&C::VSGetShaderResources) get_srv;
    decltype(&C::VSSetSamplers) set_sampler;
    decltype(&C::VSGetSamplers) get_sampler;
  };
  const Stage stages[] = {
      {"VS", &C::VSSetConstantBuffers, &C::VSGetConstantBuffers, &C::VSSetShaderResources, &C::VSGetShaderResources,
       &C::VSSetSamplers, &C::VSGetSamplers},
      {"HS", &C::HSSetConstantBuffers, &C::HSGetConstantBuffers, &C::HSSetShaderResources, &C::HSGetShaderResources,
       &C::HSSetSamplers, &C::HSGetSamplers},
      {"DS", &C::DSSetConstantBuffers, &C::DSGetConstantBuffers, &C::DSSetShaderResources, &C::DSGetShaderResources,
       &C::DSSetSamplers, &C::DSGetSamplers},
      {"GS", &C::GSSetConstantBuffers, &C::GSGetConstantBuffers, &C::GSSetShaderResources, &C::GSGetShaderResources,
       &C::GSSetSamplers, &C::GSGetSamplers},
      {"PS", &C::PSSetConstantBuffers, &C::PSGetConstantBuffers, &C::PSSetShaderResources, &C::PSGetShaderResources,
       &C::PSSetSamplers, &C::PSGetSamplers},
      {"CS", &C::CSSetConstantBuffers, &C::CSGetConstantBuffers, &C::CSSetShaderResources, &C::CSGetShaderResources,
       &C::CSSetSamplers, &C::CSGetSamplers},
  };
  auto *c = context.Get();
  for (auto &stage : stages) {
    ranges(
        stage.name, cb.Get(), D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,
        [&](UINT start, UINT count, ID3D11Buffer *const *values) { (c->*stage.set_cb)(start, count, values); },
        [&](UINT start, UINT count, ID3D11Buffer **values) { (c->*stage.get_cb)(start, count, values); }
    );
    ranges(
        stage.name, srv.Get(), D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT,
        [&](UINT start, UINT count, ID3D11ShaderResourceView *const *values) {
          (c->*stage.set_srv)(start, count, values);
        },
        [&](UINT start, UINT count, ID3D11ShaderResourceView **values) { (c->*stage.get_srv)(start, count, values); }
    );
    ranges(
        stage.name, sampler.Get(), D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT,
        [&](UINT start, UINT count, ID3D11SamplerState *const *values) {
          (c->*stage.set_sampler)(start, count, values);
        },
        [&](UINT start, UINT count, ID3D11SamplerState **values) { (c->*stage.get_sampler)(start, count, values); }
    );
  }
  std::vector<UINT> zeros(D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT);
  ranges(
      "IA vertex buffers", vertices.Get(), D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT,
      [&](UINT start, UINT count, ID3D11Buffer *const *values) {
        c->IASetVertexBuffers(start, count, values, zeros.data(), zeros.data());
      },
      [&](UINT start, UINT count, ID3D11Buffer **values) {
        c->IAGetVertexBuffers(start, count, values, nullptr, nullptr);
      },
      true
  );
  ranges(
      "CS UAVs", uav.Get(), D3D11_1_UAV_SLOT_COUNT,
      [&](UINT start, UINT count, ID3D11UnorderedAccessView *const *values) {
        c->CSSetUnorderedAccessViews(start, count, values, nullptr);
      },
      [&](UINT start, UINT count, ID3D11UnorderedAccessView **values) {
        c->CSGetUnorderedAccessViews(start, count, values);
      }
  );
  ranges(
      "OM UAVs", uav.Get(), D3D11_1_UAV_SLOT_COUNT,
      [&](UINT start, UINT count, ID3D11UnorderedAccessView *const *values) {
        c->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, start, count, values, nullptr);
      },
      [&](UINT start, UINT count, ID3D11UnorderedAccessView **values) {
        c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, start, count, values);
      }
  );

  step("stream output targets past the %u slots", D3D11_SO_BUFFER_SLOT_COUNT);
  auto so = buffer(device.Get(), 256, D3D11_BIND_STREAM_OUTPUT);
  const UINT so_offset = 0;
  ID3D11Buffer *so_list[] = {so.Get()};
  c->SOSetTargets(1, so_list, &so_offset);
  const auto so_canary = reinterpret_cast<ID3D11Buffer *>(uintptr_t(0x5a5a5a50));
  std::vector<ID3D11Buffer *> so_got(2 * D3D11_SO_BUFFER_SLOT_COUNT + 1, so_canary);
  c->SOGetTargets(2 * D3D11_SO_BUFFER_SLOT_COUNT, so_got.data());
  for (UINT slot = 0; slot < 2 * D3D11_SO_BUFFER_SLOT_COUNT; slot++) {
    expect(so_got[slot] == (slot ? nullptr : so.Get()), "SOGetTargets answered slot %u", slot);
    if (so_got[slot] && so_got[slot] != so_canary)
      so_got[slot]->Release();
  }
  expect(so_got.back() == so_canary, "SOGetTargets wrote past the entries asked for");
  c->SOSetTargets(0, nullptr, nullptr);

  step(
      "OMSetRenderTargets of %u views: cut to %u, and a draw writes all of "
      "them",
      D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT
  );
  const UINT targets = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
  D3D11_TEXTURE2D_DESC target_desc{
      1, 1, 1, targets + 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET
  };
  ComPtr<ID3D11Texture2D> target, staging;
  CHECK(device->CreateTexture2D(&target_desc, nullptr, &target));
  target_desc.Usage = D3D11_USAGE_STAGING;
  target_desc.BindFlags = 0;
  target_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  CHECK(device->CreateTexture2D(&target_desc, nullptr, &staging));
  std::vector<ComPtr<ID3D11RenderTargetView>> views(targets + 1);
  std::vector<ID3D11RenderTargetView *> list(targets + 1);
  for (UINT i = 0; i <= targets; i++) {
    D3D11_RENDER_TARGET_VIEW_DESC view_desc{DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_RTV_DIMENSION_TEXTURE2DARRAY};
    view_desc.Texture2DArray = {0, i, 1};
    CHECK(device->CreateRenderTargetView(target.Get(), &view_desc, &views[i]));
    list[i] = views[i].Get();
    const float zero[4] = {};
    c->ClearRenderTargetView(list[i], zero);
  }
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  CHECK(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps));
  const D3D11_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
  // more views than there are UAV slots too, and UINT_MAX, which is D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL only
  // to OMSetRenderTargetsAndUnorderedAccessViews: each call still keeps the first eight (Wine reads eight of them)
  std::vector<ID3D11RenderTargetView *> many(D3D11_1_UAV_SLOT_COUNT + 1);
  std::copy(list.begin(), list.end(), many.begin());
  std::vector<ID3D11RenderTargetView *> bound(targets + 1);
  for (UINT count : {UINT(many.size()), last}) {
    c->OMSetRenderTargets(0, nullptr, nullptr);
    c->OMSetRenderTargets(count, many.data(), nullptr);
    c->OMGetRenderTargets(targets + 1, bound.data(), nullptr);
    for (UINT i = 0; i <= targets; i++) {
      expect(bound[i] == (i < targets ? list[i] : nullptr), "of %u views, render target %u is not the one set", count,
             i);
      if (bound[i])
        bound[i]->Release();
    }
  }
  // nine views through each setter, OMSetRenderTargetsAndUnorderedAccessViews's UAVs past them all, as Wine's: the
  // first eight kept, and a draw writes them and not the ninth
  c->RSSetViewports(1, &viewport);
  c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c->VSSetShader(vs.Get(), nullptr, 0);
  c->PSSetShader(ps.Get(), nullptr, 0);
  auto draw = [&](const char *how, auto set) {
    const float zero[4] = {};
    for (auto view : list)
      c->ClearRenderTargetView(view, zero);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    set();
    c->OMGetRenderTargets(targets + 1, bound.data(), nullptr);
    for (UINT i = 0; i <= targets; i++) {
      expect(bound[i] == (i < targets ? list[i] : nullptr), "%s: render target %u is not the one set", how, i);
      if (bound[i])
        bound[i]->Release();
    }
    c->Draw(3, 0);
    c->CopyResource(staging.Get(), target.Get());
    for (UINT i = 0; i <= targets; i++) {
      D3D11_MAPPED_SUBRESOURCE map;
      if (!expect(c->Map(staging.Get(), i, D3D11_MAP_READ, 0, &map) == S_OK, "%s: slice %u does not map", how, i))
        continue;
      const uint32_t value = *static_cast<const uint32_t *>(map.pData), want = i < targets ? (i + 1) * 0x01010101u : 0;
      expect(value == want, "%s: render target %u holds %#x, not %#x", how, i, value, want);
      c->Unmap(staging.Get(), i);
    }
  };
  draw("OMSetRenderTargets", [&] { c->OMSetRenderTargets(targets + 1, list.data(), nullptr); });
  draw("OMSetRenderTargetsAndUnorderedAccessViews", [&] {
    c->OMSetRenderTargetsAndUnorderedAccessViews(targets + 1, list.data(), nullptr, targets + 1, 0, nullptr, nullptr);
  });
  return verdict();
}
