// contract: a precise square root is within 1 ULP of the exact one: "sqrt ... 1 ULP" (D3D11.3 3.1.3.2, 22.10.21),
// which a shader that asks for precise results gets (the owner's choice: a square root not marked precise may take
// Metal's faster one, x * rsqrt(x), up to 1.7 ULP away). every float in [1, 4), where each mantissa of an even and an
// odd exponent lies, and every 256th encoding of the other positive finite floats, against the host's correctly
// rounded std::sqrt. a denormal input may be flushed to zero (3.1.3.2), so its result may be zero too
#include "d3d12_test.hpp"
#include <bit>
#include <cmath>

static const char hlsl[] = R"hlsl(
RWByteAddressBuffer dst : register(u0);
[numthreads(GROUP, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
  if (id.x >= COUNT)
    return;
  uint bits = id.x < DENSE ? 0x3f800000u + id.x : (id.x - DENSE) << 8;
  precise float root = sqrt(asfloat(bits));
  dst.Store(id.x * 4, asuint(root));
}
)hlsl";

static uint32_t
input(uint32_t i, uint32_t dense) {
  return i < dense ? 0x3f800000u + i : (i - dense) << 8;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const UINT group = D3D12_CS_THREAD_GROUP_MAX_THREADS_PER_GROUP, dense = 1u << 24;
  // the sparse encodings run up to the largest finite float, 0x7f7fffff
  const UINT count = dense + (0x7f800000u >> 8);
  step("%s: compile", compiler.dxc ? "dxil" : "dxbc");
  auto code = compiler.compile(hlsl, "cs", "cs",
                               {"GROUP=" + std::to_string(group), "COUNT=" + std::to_string(count),
                                "DENSE=" + std::to_string(dense)});
  if (!expect(!code.empty(), "shader compiled"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_UAV}};
  auto rs = root_signature(device.Get(), {std::size(params), params});
  ComPtr<ID3D12PipelineState> pso;
  D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(code)};
  CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
  const UINT64 bytes = UINT64(count) * sizeof(UINT);
  auto dst = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(dst && readback, "buffers"))
    return verdict();
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  step("run %u square roots", count);
  list->SetComputeRootSignature(rs.Get());
  list->SetComputeRootUnorderedAccessView(0, dst->GetGPUVirtualAddress());
  list->Dispatch((count + group - 1) / group, 1, 1);
  transition(list.Get(), dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(readback.Get(), 0, dst.Get(), 0, bytes);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  const UINT *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  UINT wrong = 0;
  for (UINT i = 0; i < count; i++) {
    float x = std::bit_cast<float>(input(i, dense)), want = std::sqrt(x);
    // finite non-negative floats order as their encodings
    int64_t apart = std::abs(int64_t(got[i]) - int64_t(std::bit_cast<uint32_t>(want)));
    bool flushed = std::fpclassify(x) == FP_SUBNORMAL && got[i] == 0;
    if (apart <= 1 || flushed)
      continue;
    if (wrong++ < 8)
      expect(false, "sqrt(%a) = %a, exact %a, %lld ULP apart", x, std::bit_cast<float>(got[i]), want,
             (long long)apart);
  }
  expect(!wrong, "%u of %u precise square roots more than 1 ULP from the exact one", wrong, count);
  readback->Unmap(0, nullptr);
  return verdict();
}
