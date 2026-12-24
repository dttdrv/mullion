// contract: a program's pipeline archive holds the pipelines of the converter version that runs and of no other. no
// version finds a pipeline another one archived: so its files name the version that wrote them (AIRCONV_VERSION, then
// a digit for the files' own layout), and a device removes the files of older ones, those named before versions had
// their own among them, and leaves those of a newer one, which another runtime may share the folder with. Metal reads
// a file whole into the process's memory when it opens it, so a device opens none until a pipeline is made that the
// store records a file of, and then that file alone, where it finds the pipeline. the files of the other versions here
// are copies of this version's own, which Metal would read as well as the originals.
#include "d3d12_test.hpp"
#include "../../src/airconv/airconv_public.h"
#include "../../src/winemetal/winemetal.h"
#include <algorithm>
#include <map>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
float4 ps() : SV_Target { return 1; }
)hlsl";

// the names of the archive's files in `directory`
static std::vector<std::string>
archive_files(const std::string &directory) {
  std::vector<std::string> names;
  WIN32_FIND_DATAA found;
  auto first = FindFirstFileA((directory + "\\pipelines_*").c_str(), &found);
  for (bool more = first != INVALID_HANDLE_VALUE; more; more = FindNextFileA(first, &found))
    names.push_back(found.cFileName);
  FindClose(first);
  return names;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  char temporary[MAX_PATH], directory[MAX_PATH];
  WCHAR wide[MAX_PATH];
  GetTempPathA(sizeof(temporary), temporary);
  auto unix_name = (char *(__cdecl *)(const WCHAR *))GetProcAddress(GetModuleHandleA("kernel32"), "wine_get_unix_file_name");
  if (!temporary_directory(temporary, "av", directory) || !MultiByteToWideChar(CP_ACP, 0, directory, -1, wide, MAX_PATH))
    return printf("failed: no temporary directory\n"), 1;
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "1");
  SetEnvironmentVariableA("MULLION_SHADER_CACHE_PATH", unix_name(wide));
  // the calls counted are a creation's own: its Metal pipeline is made at the create call here
  SetEnvironmentVariableA("MULLION_D3D12_DEFER_PIPELINES", "0");
  auto winemetal = LoadLibraryA("winemetal.dll");
  auto time_calls = (decltype(&WMTDiagTimeCalls))GetProcAddress(winemetal, "WMTDiagTimeCalls");
  auto totals = (decltype(&WMTDiagTakeCalls))GetProcAddress(winemetal, "WMTDiagTakeCalls");
  CHECK(time_calls && totals ? S_OK : E_FAIL);
  time_calls();

  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12RootSignature> rs;
  ComPtr<ID3D12PipelineState> pipeline;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.VS = bytecode(vs), .PS = bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = UINT_MAX;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  // the calls a device and its first pipeline make, by name, and those of the pipeline's creation alone: the device
  // may open the archive for pipelines of its own
  struct Calls {
    std::map<std::string, uint64_t> device, pipeline;
  };
  auto first_pipeline = [&] {
    static WMTDiagCall calls[WMTUnixCallCount];
    Calls named;
    auto add = [&](std::map<std::string, uint64_t> &to) {
      totals(calls, WMTUnixCallCount);
      for (auto &[count, ticks, name] : calls)
        if (name)
          to[name] += count;
    };
    totals(calls, WMTUnixCallCount);
    if (!expect(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))), "device created"))
      return named;
    desc.pRootSignature = (rs = root_signature(device.Get(), {})).Get();
    add(named.device);
    expect(SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))), "pipeline created");
    add(named.pipeline);
    for (auto &[name, count] : named.pipeline)
      named.device[name] += count;
    // the device's end writes its archive
    pipeline.Reset(), rs.Reset(), device.Reset();
    return named;
  };

  step("a device's archive");
  first_pipeline();
  auto own = archive_files(directory);
  if (!expect(!own.empty(), "no archive file written"))
    return verdict();
  // what the files of other versions are called, after those of this one
  std::vector<std::string> others, newer;
  auto named = [](unsigned metal, const char *version, unsigned long long file) {
    char name[64];
    snprintf(name, sizeof(name), "pipelines_%u_%s%llu.metallib", metal, version, file);
    return std::string(name);
  };
  for (auto &name : own) {
    unsigned metal, version;
    unsigned long long file;
    char end;
    if (!expect(sscanf(name.c_str(), "pipelines_%u_v%u_%llu.metalli%c", &metal, &version, &file, &end) == 4 && end == 'b',
                "%s names no converter version", name.c_str()) ||
        !expect(version == AIRCONV_VERSION * 10 + 1, "%s is of version %u, want %u", name.c_str(), version,
                AIRCONV_VERSION * 10 + 1))
      continue;
    auto copy = [&](const std::string &other, std::vector<std::string> &to) {
      if (CopyFileA((std::string(directory) + "\\" + name).c_str(), (std::string(directory) + "\\" + other).c_str(), TRUE))
        to.push_back(other);
    };
    copy(named(metal, "", file), others);
    // the last layout's, which had no digit of its own, and the version before
    copy(named(metal, ("v" + std::to_string(AIRCONV_VERSION) + "_").c_str(), 0), others);
    copy(named(metal, ("v" + std::to_string(version - 10) + "_").c_str(), file), others);
    copy(named(metal, ("v" + std::to_string(version + 10) + "_").c_str(), file), newer);
  }
  if (!expect(!others.empty() && !newer.empty(), "no file of another version made"))
    return verdict();

  step("a device after files of other versions were written");
  auto calls = first_pipeline();
  // the pipeline's own file, and no other: nothing is added, so there is no archive to add to either
  expect(calls.device["MTLDevice_newBinaryArchive"] == 1, "%llu archives opened, want the pipeline's one",
         (unsigned long long)calls.device["MTLDevice_newBinaryArchive"]);
  expect(calls.pipeline["MTLDevice_newRenderPipelineState"] == 1, "%llu Metal pipeline creations, want the archive's one",
         (unsigned long long)calls.pipeline["MTLDevice_newRenderPipelineState"]);
  auto now = archive_files(directory);
  for (auto &other : others)
    expect(std::find(now.begin(), now.end(), other) == now.end(), "%s is still there", other.c_str());
  for (auto &name : own)
    expect(std::find(now.begin(), now.end(), name) != now.end(), "this version's %s was removed", name.c_str());
  for (auto &name : newer)
    expect(std::find(now.begin(), now.end(), name) != now.end(), "a newer version's %s was removed", name.c_str());
  return verdict();
}
