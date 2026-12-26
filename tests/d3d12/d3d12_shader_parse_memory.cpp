// contract: creating many pipelines with unique shaders on a cold cache does not retain every shader's parsed SM50
// conversion state for the lifetime of each live ID3D12PipelineState. A bounded device-level parse cache keeps
// recently used parses available for sequential pipeline sharing (0a878363) while evicting older idle parses once the
// budget is exceeded. 120 live compute pipelines built from unique ~92 KB SHEX shaders (~11 MB of DXBC instructions)
// must keep resident memory growth below budget. The first and last pipelines must still dispatch after the
// application releases all its shader bytecode.
#include "d3d12_test.hpp"
#include "../dxbc_tokens.hpp"
#include <psapi.h>
#include <vector>

static INT64
resident_kb() {
  PROCESS_MEMORY_COUNTERS counters{sizeof(counters)};
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) || !counters.WorkingSetSize)
    return -1;
  return INT64(counters.WorkingSetSize >> 10);
}

// Clones a compiled DXBC compute shader by replacing its seed immediate with `seed` and repeating the `+ 1u` iadd
// instruction `repeats` times without calling fxc in a loop.
static std::string
make_unique_shader(const std::string &base, uint32_t seed, uint32_t repeats) {
  using namespace dxbc_tokens;
  return dxbc_tokens::rewrite(base, [&](dxbc_tokens::Words &words) {
    if (words.size() < 4)
      return false;
    dxbc_tokens::Words out;
    out.reserve(words.size() + repeats * 8);
    out.push_back(words[0]);
    out.push_back(0); // length patched at end
    bool found_seed = false, found_add = false;
    size_t i = 2;
    while (i < words.size()) {
      uint32_t tok = words[i];
      uint32_t op = tok & D3D10_SB_OPCODE_TYPE_MASK;
      uint32_t len = (tok & D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH_MASK) >> D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH_SHIFT;
      if (op == D3D10_SB_OPCODE_CUSTOMDATA) {
        if (i + 1 >= words.size())
          return false;
        len = words[i + 1];
      }
      if (!len || i + len > words.size())
        return false;
      // Look for the mov/iadd containing our 0x12340000u seed literal, or iadd with literal 1u.
      size_t seed_pos = ~size_t(0);
      for (size_t k = 1; k < len; k++) {
        if (words[i + k] == 0x12340000u)
          seed_pos = i + k;
      }
      if (seed_pos != ~size_t(0)) {
        found_seed = true;
        for (size_t k = 0; k < len; k++)
          out.push_back((i + k == seed_pos) ? seed : words[i + k]);
      } else if (!found_add && op == D3D10_SB_OPCODE_IADD) {
        found_add = true;
        // Keep the original `+ 1u` instruction, then emit `repeats` copies of `+ 0u` (`iadd r, r, l(0)`):
        // SM50Initialize parses every instruction into SM50ShaderInternal::bbs, while LLVM folds `+ 0` away so the
        // compiled Metal pipeline stays tiny even under Metal GPU Shader Validation (--validate).
        for (size_t k = 0; k < len; k++)
          out.push_back(words[i + k]);
        for (uint32_t r = 0; r < repeats; r++) {
          for (size_t k = 0; k < len; k++)
            out.push_back((k + 1 == len && words[i + k] == 1u) ? 0u : words[i + k]);
        }
      } else {
        for (size_t k = 0; k < len; k++)
          out.push_back(words[i + k]);
      }
      i += len;
    }
    if (!found_seed || !found_add)
      return false;
    out[1] = uint32_t(out.size());
    words = std::move(out);
    return true;
  });
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "0");
  SetEnvironmentVariableA("MULLION_D3D12_DEFER_PIPELINES", "0");

  // Depend on the thread ID so fxc cannot fold the addition into the seed.
  static const char cs_src[] = R"hlsl(
RWByteAddressBuffer dst : register(u0);
[numthreads(1, 1, 1)]
void cs(uint3 tid : SV_DispatchThreadID) {
  uint v = tid.x ^ 0x12340000u;
  v = v + 1u;
  dst.Store(0, v);
}
)hlsl";
  auto base = compiler.compile(cs_src, "cs", "cs");
  CHECK(!base.empty() ? S_OK : E_FAIL);

  constexpr UINT kPipelines = 120;
  constexpr uint32_t kRepeats = 3500;
  std::vector<std::string> codes(kPipelines);
  for (UINT i = 0; i < kPipelines; i++) {
    codes[i] = make_unique_shader(base, 0x12340000u + i, kRepeats);
    CHECK(!codes[i].empty() ? S_OK : E_FAIL);
  }
  printf("fact: generated %u unique DXBC shaders (%zu KB each)\n", kPipelines, codes[0].size() >> 10);

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto rs = root_signature(device.Get(), {1, &param});
  CHECK(rs ? S_OK : E_FAIL);

  // Warm up one pipeline so one-time runtime allocations settle.
  {
    ComPtr<ID3D12PipelineState> warm;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(codes[0])};
    CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&warm)));
  }

  INT64 rss_before = resident_kb();
  std::vector<ComPtr<ID3D12PipelineState>> live;
  live.reserve(kPipelines);
  for (UINT i = 0; i < kPipelines; i++) {
    ComPtr<ID3D12PipelineState> pso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(codes[i])};
    CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
    live.push_back(pso);
  }
  INT64 rss_after = resident_kb();
  if (rss_before < 0 || rss_after < 0)
    return printf("failed: no working set measurement\n"), 1;
  INT64 delta_kb = rss_after - rss_before;
  printf("fact: resident memory growth across %u live pipelines = %+lld KB\n", kPipelines, (long long)delta_kb);

  codes.clear();
  auto dst = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), live.front().Get(), IID_PPV_ARGS(&list)));
  list->SetComputeRootSignature(rs.Get());
  list->SetComputeRootUnorderedAccessView(0, dst->GetGPUVirtualAddress());
  list->Dispatch(1, 1, 1);
  list->SetPipelineState(live.back().Get());
  list->SetComputeRootUnorderedAccessView(0, dst->GetGPUVirtualAddress() + 16);
  list->Dispatch(1, 1, 1);
  transition(list.Get(), dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), dst.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  uint32_t *got = nullptr;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  uint32_t first = got[0], last = got[4];
  readback->Unmap(0, nullptr);
  step("dispatch after parse eviction and caller bytecode release");
  expect(first == 0x12340001u, "first pipeline got %#x want %#x", first, 0x12340001u);
  expect(last == 0x12340000u + kPipelines, "last pipeline got %#x want %#x", last, 0x12340000u + kPipelines);

  constexpr INT64 kBudgetKB = 68 * 1024;
  step("live pipelines do not retain unbounded parsed SM50 conversion state");
  expect(delta_kb < kBudgetKB,
         "resident memory grew %lld KB across %u unique pipelines (budget %lld KB)",
         (long long)delta_kb, kPipelines, (long long)kBudgetKB);
  return verdict();
}
