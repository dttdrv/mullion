// contract: pipeline replay records (d3d12_pipeline_replay.cpp) store each unique shader bytecode and root signature
// blob once by content digest instead of embedding full copies in every pipeline record. 64 graphics pipelines sharing
// one vertex and one pixel shader (each padded with 128 KB of DXBC/DXIL private data, differing only in depth bias)
// must grow the shader cache database by less than 4x the size of a single copy of both shaders (plus 2 MB overhead for
// converted functions and SQLite pages), instead of ~64x (~16 MB). After removing the Metal pipeline archive files, a
// second process opening the same cache must replay the recorded pipelines cleanly and draw the expected pixels.
#include "d3d12_test.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

static const char hlsl[] = R"hlsl(
cbuffer C : register(b0) { uint value; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1);
}
uint ps(float4 pos : SV_Position) : SV_Target { return value; }
)hlsl";

static std::string
with_private_data(const std::string &code, size_t bytes, uint8_t seed) {
  constexpr size_t size_at = 24, count_at = 28, offsets_at = 32;
  uint32_t count = 0, size = 0;
  memcpy(&count, code.data() + count_at, 4);
  std::string out = code.substr(0, offsets_at + 4 * count);
  std::string parts = code.substr(offsets_at + 4 * count);
  for (uint32_t i = 0; i < count; i++) {
    uint32_t offset = 0;
    memcpy(&offset, out.data() + offsets_at + 4 * i, 4);
    offset += 4;
    memcpy(out.data() + offsets_at + 4 * i, &offset, 4);
  }
  uint32_t added = uint32_t(out.size() + 4 + parts.size());
  out.append(reinterpret_cast<const char *>(&added), 4);
  out += parts;
  out.append("PRIV", 4);
  uint32_t length = uint32_t(bytes);
  out.append(reinterpret_cast<const char *>(&length), 4);
  for (size_t i = 0; i < bytes; i++)
    out.push_back(char(uint8_t(seed + i * 131)));
  count++;
  size = uint32_t(out.size());
  memcpy(out.data() + count_at, &count, 4);
  memcpy(out.data() + size_at, &size, 4);
  dxbc::sign(out);
  return out;
}

static uint64_t
db_bytes(const std::filesystem::path &dir) {
  uint64_t total = 0;
  std::error_code ec;
  for (auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec))
      continue;
    auto name = entry.path().filename().string();
    if (name.starts_with("shaders_"))
      total += entry.file_size(ec);
  }
  return total;
}

static size_t
archive_count(const std::filesystem::path &dir) {
  size_t count = 0;
  std::error_code ec;
  for (auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec))
      continue;
    auto name = entry.path().filename().string();
    if (name.starts_with("pipelines_") && name.ends_with(".metallib"))
      count++;
  }
  return count;
}

static std::string
unix_path_for(const std::string &win_path) {
  using UnixName = char *(CDECL *)(const WCHAR *);
  auto fn = (UnixName)GetProcAddress(GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name");
  if (!fn)
    return {};
  int wlen = MultiByteToWideChar(CP_UTF8, 0, win_path.c_str(), -1, nullptr, 0);
  std::wstring wide(wlen, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, win_path.c_str(), -1, wide.data(), wlen);
  char *raw = fn(wide.c_str());
  if (!raw)
    return {};
  std::string out(raw);
  HeapFree(GetProcessHeap(), 0, raw);
  return out;
}

constexpr UINT kPipelines = 64;
constexpr size_t kPrivateBytes = 128 << 10;

static int
record_child(Compiler &compiler, const std::string &) {
  auto vs = compiler.compile(hlsl, "vs", "vs");
  auto ps = compiler.compile(hlsl, "ps", "ps");
  CHECK(!vs.empty() && !ps.empty() ? S_OK : E_FAIL);
  vs = with_private_data(vs, kPrivateBytes, 1);
  ps = with_private_data(ps, kPrivateBytes, 2);

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  param.Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {1, &param});
  CHECK(rs ? S_OK : E_FAIL);

  for (UINT i = 0; i < kPipelines; i++) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.RasterizerState.DepthBias = INT(i + 1);
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc = {1, 0};
    ComPtr<ID3D12PipelineState> pso;
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
  }
  // Also record a compute pipeline with a padded shader to exercise the compute replay path.
  auto cs = compiler.compile("RWByteAddressBuffer out_buf : register(u0); [numthreads(1,1,1)] void cs() { out_buf.Store(0, 1); }", "cs", "cs");
  CHECK(!cs.empty() ? S_OK : E_FAIL);
  cs = with_private_data(cs, kPrivateBytes, 3);
  D3D12_ROOT_PARAMETER cs_param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto cs_rs = root_signature(device.Get(), {1, &cs_param});
  CHECK(cs_rs ? S_OK : E_FAIL);
  D3D12_COMPUTE_PIPELINE_STATE_DESC cs_desc{cs_rs.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> cs_pso;
  CHECK(device->CreateComputePipelineState(&cs_desc, IID_PPV_ARGS(&cs_pso)));
  return 0;
}

static int
replay_child(Compiler &compiler, const std::string &, const std::string &cache_win) {
  auto vs = compiler.compile(hlsl, "vs", "vs");
  auto ps = compiler.compile(hlsl, "ps", "ps");
  CHECK(!vs.empty() && !ps.empty() ? S_OK : E_FAIL);
  vs = with_private_data(vs, kPrivateBytes, 1);
  ps = with_private_data(ps, kPrivateBytes, 2);

  // Creating the device starts replay::Prebuild on background threads.
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  // Wait up to 30 s for replay::Prebuild to compile and serialize at least one pipeline archive shard.
  bool replayed = false;
  for (int waited = 0; waited < 30000; waited += 100) {
    if (archive_count(cache_win) > 0) {
      replayed = true;
      break;
    }
    Sleep(100);
  }
  if (!replayed) {
    printf("failed: replay::Prebuild produced no archive shards\n");
    return 1;
  }

  // Also create and draw with one of the recorded pipelines to verify rendered output.
  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  param.Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {1, &param});
  CHECK(rs ? S_OK : E_FAIL);
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.RasterizerState.DepthBias = 1;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));

  ComPtr<ID3D12Resource> target;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                         D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                        IID_PPV_ARGS(&target)));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 256 * 8, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(readback ? S_OK : E_FAIL);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)));

  D3D12_VIEWPORT vp{0, 0, 8, 8, 0, 1};
  D3D12_RECT sc{0, 0, 8, 8};
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->SetGraphicsRootSignature(rs.Get());
  list->SetPipelineState(pso.Get());
  list->SetGraphicsRoot32BitConstant(0, 0xCAFE, 0);
  list->RSSetViewports(1, &vp);
  list->RSSetScissorRects(1, &sc);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
      src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  dst.PlacedFootprint = {0, {DXGI_FORMAT_R32_UINT, 8, 8, 1, 256}};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  uint32_t *got = nullptr;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  uint32_t px = got[0];
  readback->Unmap(0, nullptr);
  if (px != 0xCAFE) {
    printf("failed: pixel=%#x want=0xcafe\n", px);
    return 1;
  }
  return 0;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  if (argc > 3 && !strcmp(argv[2], "record"))
    return record_child(compiler, argv[3]);
  if (argc > 4 && !strcmp(argv[2], "replay"))
    return replay_child(compiler, argv[3], argv[4]);

  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  GetModuleFileNameA(nullptr, exe, sizeof(exe));
  GetTempPathA(sizeof(temporary), temporary);
  if (!temporary_directory(temporary, "rm", directory))
    return printf("failed: no temporary directory\n"), 1;
  std::string cache_unix = unix_path_for(directory);
  if (cache_unix.empty())
    return printf("failed: wine_get_unix_file_name unavailable\n"), 1;

  // Set in the parent before spawning children so Mullion reads them before any DLL initializes.
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "1");
  SetEnvironmentVariableA("MULLION_SHADER_CACHE_PATH", cache_unix.c_str());
  SetEnvironmentVariableA("MULLION_D3D12_DEFER_PIPELINES", "0");
  SetEnvironmentVariableA("MULLION_USE_DEFAULT_METAL_CACHE", "1");

  auto run = [&](const std::string &args) {
    std::string cmd = std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " " + args;
    STARTUPINFOA startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    DWORD status = ~0u;
    if (!CreateProcessA(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
      return status;
    if (WaitForSingleObject(process.hProcess, 180000) != WAIT_OBJECT_0)
      TerminateProcess(process.hProcess, ~0u), WaitForSingleObject(process.hProcess, 60000);
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread), CloseHandle(process.hProcess);
    return status;
  };

  step("record %u pipelines sharing two %zu KB shaders", kPipelines, kPrivateBytes >> 10);
  DWORD rec_rc = run("record \"" + cache_unix + "\"");
  expect(rec_rc == 0, "record child exited with %lu", rec_rc);

  uint64_t bytes = db_bytes(directory);
  uint64_t budget = 4 * (2 * kPrivateBytes) + (2ull << 20);
  printf("fact: shader cache DB after %u shared-shader pipelines = %llu KB (budget %llu KB)\n",
         kPipelines, (unsigned long long)(bytes >> 10), (unsigned long long)(budget >> 10));
  step("shader cache DB deduplicates shared shader bytecodes across replay records");
  expect(bytes > 0 && bytes < budget,
         "shader cache DB grew to %llu KB (>= %llu KB budget): shader bytecode was duplicated per pipeline",
         (unsigned long long)(bytes >> 10), (unsigned long long)(budget >> 10));

  // a leftover shard would let the replay check pass without rebuilding anything
  std::error_code ec;
  for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
    auto name = it->path().filename().string();
    if (name.starts_with("pipelines_") && name.ends_with(".metallib")) {
      std::filesystem::remove(it->path(), ec);
      if (ec)
        break;
    }
  }
  if (ec)
    return printf("failed: clearing pipeline archives: %s\n", ec.message().c_str()), 1;
  step("replay recorded pipelines in a fresh process after clearing binary archives");
  DWORD rep_rc = run("replay \"" + cache_unix + "\" \"" + directory + "\"");
  expect(rep_rc == 0, "replay child exited with %lu", rep_rc);

  std::filesystem::remove_all(directory, ec);
  return verdict();
}
