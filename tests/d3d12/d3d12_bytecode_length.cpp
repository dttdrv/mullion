// contract: a shader whose stated length (D3D12_SHADER_BYTECODE::BytecodeLength) runs past its container is refused,
// and nothing past the container is read. a container states its own size in its header (DxilContainer.h,
// DxilContainerHeader::ContainerSizeInBytes), and Microsoft's parser refuses a container given with another size
// (D3D12TranslationLayer's DXBCParser, BlobContainer.cpp, CDXBCParser::ReadDXBC), so the pipeline is E_INVALIDARG.
// the bytes after the container are not the application's to have us read: the test puts each shader at the end of a
// page with no access after it, and states a page more. a read there faults, which ends the test (tests/trace.hpp).
// a pipeline of the same shader at its own length is made after each refusal: the refused one left it nothing.
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
struct V { float4 pos : SV_Position; };
V vs(float3 pos : POSITION) { V v; v.pos = float4(pos, 1); return v; }
float4 ps(V v) : SV_Target { return float4(1, 0, 0, 1); }
RWStructuredBuffer<uint> numbers : register(u0);
[numthreads(8, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) { numbers[id.x] = id.x; }
)hlsl";

// a copy of `code` that ends where a page with no access starts
static const char *
before_a_hole(const std::string &code) {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  const size_t page = info.dwPageSize, pages = (code.size() + page - 1) / page;
  auto base = (char *)VirtualAlloc(nullptr, (pages + 1) * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  DWORD old;
  if (!base || !VirtualProtect(base + pages * page, page, PAGE_NOACCESS, &old))
    return nullptr;
  char *at = base + pages * page - code.size();
  memcpy(at, code.data(), code.size());
  return at;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: no DXC\n"), 77;
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"), cs = compiler.compile(hlsl, "cs", "cs");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  if (vs.empty() || ps.empty() || cs.empty())
    return printf("failed: the shaders did not compile\n"), 1;
  const char *vs_at = before_a_hole(vs), *ps_at = before_a_hole(ps), *cs_at = before_a_hole(cs);
  if (!vs_at || !ps_at || !cs_at)
    return printf("failed: no page with no access\n"), 1;

  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto rs = root_signature(device.Get(), {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  const D3D12_INPUT_ELEMENT_DESC element{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT};
  auto graphics = [&](D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs.Get();
    desc.VS = vertex, desc.PS = pixel;
    desc.InputLayout = {&element, 1};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = {1, 0};
    ComPtr<ID3D12PipelineState> pso;
    return device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
  };
  auto compute = [&](D3D12_SHADER_BYTECODE code) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), code};
    ComPtr<ID3D12PipelineState> pso;
    return device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
  };
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  const size_t more = info.dwPageSize;
  const D3D12_SHADER_BYTECODE vs_own{vs_at, vs.size()}, ps_own{ps_at, ps.size()}, cs_own{cs_at, cs.size()};
  const D3D12_SHADER_BYTECODE vs_past{vs_at, vs.size() + more}, ps_past{ps_at, ps.size() + more},
      cs_past{cs_at, cs.size() + more};

  step("each pipeline at the shaders' own lengths");
  HRESULT hr = graphics(vs_own, ps_own);
  expect(hr == S_OK, "graphics: %08lx", hr);
  hr = compute(cs_own);
  expect(hr == S_OK, "compute: %08lx", hr);
  for (int round = 0; round < 2; round++) {
    step("round %d, compute: a stated length a page past the container", round);
    hr = compute(cs_past);
    expect(hr == E_INVALIDARG, "%08lx, want E_INVALIDARG", hr);
    step("round %d, graphics: the vertex shader's stated length a page past it", round);
    hr = graphics(vs_past, ps_own);
    expect(hr == E_INVALIDARG, "%08lx, want E_INVALIDARG", hr);
    step("round %d, graphics: the pixel shader's stated length a page past it", round);
    hr = graphics(vs_own, ps_past);
    expect(hr == E_INVALIDARG, "%08lx, want E_INVALIDARG", hr);
    step("round %d, both pipelines at the shaders' own lengths after the refusals", round);
    hr = graphics(vs_own, ps_own);
    expect(hr == S_OK, "graphics: %08lx", hr);
    hr = compute(cs_own);
    expect(hr == S_OK, "compute: %08lx", hr);
  }
  return verdict();
}
