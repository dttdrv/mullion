// contract: a pipeline two processes archived in two files of one cache folder is found in either of them. a process has
// one device per adapter (D3D12CreateDevice gives the existing one), so two writers of one folder are two processes:
// they start together, make the same pipelines at once, so each compiles them and adds them to an archive of its own,
// and end together, so both write their files and record each pipeline's file in the store
// (ShaderCache::setArchived) at once. the two files have names of their own, though written in the same second. every
// pipeline's list then names both files: a later process finds every pipeline with either file moved away, and adds
// none to an archive (MTLBinaryArchive_add, the bridge's call counts). a list that lost one of the two files to the
// other process's update finds nothing once the other is gone, and compiles and adds the pipeline again. every step is
// a process of its own (`child <step> <folder>`), so the store is read as written:
// - `write` makes a device and its pipelines, two of them at once;
// - `read` makes the pipelines, with one of the files moved away.
#include "d3d12_test.hpp"
#include "../../src/winemetal/winemetal.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
float4 ps() : SV_Target { return 1; }
)hlsl";

// one pipeline for each: the same shaders, another target format
static const DXGI_FORMAT formats[] = {
    DXGI_FORMAT_R8G8B8A8_UNORM,     DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
    DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16_FLOAT,
    DXGI_FORMAT_R32_FLOAT,          DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R16_FLOAT,
    DXGI_FORMAT_R11G11B10_FLOAT,    DXGI_FORMAT_R8G8_UNORM,     DXGI_FORMAT_R16_UNORM,
};
constexpr unsigned kPipelines = sizeof(formats) / sizeof(*formats);

// the archive's files in `directory`
static std::vector<std::string>
archive_files(const std::string &directory) {
  std::vector<std::string> names;
  WIN32_FIND_DATAA found;
  auto first = FindFirstFileA((directory + "\\pipelines_*.metallib").c_str(), &found);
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
  auto unix_name = (char *(__cdecl *)(const WCHAR *))GetProcAddress(GetModuleHandleA("kernel32"), "wine_get_unix_file_name");
  auto unix_path = [&](const std::string &path) {
    WCHAR wide[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, wide, MAX_PATH);
    return std::string(unix_name(wide));
  };
  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  GetModuleFileNameA(nullptr, exe, sizeof(exe));

  if (argc > 4 && !strcmp(argv[2], "child")) {
    const std::string role = argv[3];
    SetEnvironmentVariableA("MULLION_SHADER_CACHE", "1");
    SetEnvironmentVariableA("MULLION_SHADER_CACHE_PATH", unix_path(argv[4]).c_str());
    // the Metal pipelines are made at the create calls, on the threads that make them
    SetEnvironmentVariableA("MULLION_D3D12_DEFER_PIPELINES", "0");
    auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
    if (vs.empty() || ps.empty())
      return printf("failed: HLSL did not compile\n"), 1;
    auto winemetal = LoadLibraryA("winemetal.dll");
    auto time_calls = (decltype(&WMTDiagTimeCalls))GetProcAddress(winemetal, "WMTDiagTimeCalls");
    auto totals = (decltype(&WMTDiagTakeCalls))GetProcAddress(winemetal, "WMTDiagTakeCalls");
    CHECK(time_calls && totals ? S_OK : E_FAIL);
    time_calls();
    // the two writers step together: each says it has reached a step (its own event) and waits for the other's
    const unsigned devices = 1;
    const bool writing = role == "write-a" || role == "write-b";
    auto together = [&](unsigned step) {
      if (!writing)
        return;
      const char own = role.back(), other = own == 'a' ? 'b' : 'a';
      auto name = [&](char who) { return std::string("mullion_archive_files_") + who + char('0' + step); };
      SetEvent(CreateEventA(nullptr, TRUE, FALSE, name(own).c_str()));
      WaitForSingleObject(CreateEventA(nullptr, TRUE, FALSE, name(other).c_str()), 60000);
    };
    std::atomic<unsigned> made{0};
    auto run = [&] {
      ComPtr<ID3D12Device> device;
      if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return together(1), together(2);
      auto rs = root_signature(device.Get(), {});
      std::vector<ComPtr<ID3D12PipelineState>> pipelines(kPipelines);
      together(1);
      for (unsigned i = 0; i < kPipelines; i++) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.pRootSignature = rs.Get(), .VS = bytecode(vs), .PS = bytecode(ps)};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = formats[i];
        desc.SampleDesc.Count = 1;
        if (SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[i]))))
          made++;
      }
      together(2);
      // the device's end writes its archive and records its pipelines' file
      pipelines.clear(), rs.Reset(), device.Reset();
    };
    static WMTDiagCall calls[WMTUnixCallCount];
    totals(calls, WMTUnixCallCount);
    run();
    expect(made == devices * kPipelines, "%u of %u pipelines created", made.load(), devices * kPipelines);
    uint64_t adds = 0;
    totals(calls, WMTUnixCallCount);
    for (auto &[count, ticks, name] : calls)
      if (name && !strcmp(name, "MTLBinaryArchive_add"))
        adds += count;
    if (writing)
      expect(adds == devices * kPipelines, "%llu pipelines added to the archive, want its %u",
             (unsigned long long)adds, kPipelines);
    else
      expect(!adds, "%llu pipelines added to an archive again: their lists lost the file that is still there",
             (unsigned long long)adds);
    return verdict();
  }

  GetTempPathA(sizeof(temporary), temporary);
  if (!temporary_directory(temporary, "ai", directory))
    return printf("failed: no temporary directory\n"), 1;
  auto start = [&](const char *step, PROCESS_INFORMATION &process) {
    std::string command =
        std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " child " + step + " \"" + directory + "\"";
    STARTUPINFOA startup{sizeof(startup)};
    return CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process);
  };
  auto ended = [&](PROCESS_INFORMATION &process) -> DWORD {
    DWORD status = ~0u;
    if (WaitForSingleObject(process.hProcess, 120000) != WAIT_OBJECT_0)
      TerminateProcess(process.hProcess, ~0u), WaitForSingleObject(process.hProcess, 60000);
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread), CloseHandle(process.hProcess);
    return status;
  };
  auto run = [&](const char *step) -> DWORD {
    PROCESS_INFORMATION process{};
    return start(step, process) ? ended(process) : ~0u;
  };

  step("two processes make the same pipelines and end at once");
  PROCESS_INFORMATION a{}, b{};
  bool started = start("write-a", a) && start("write-b", b);
  DWORD a_status = started ? ended(a) : ~0u, b_status = started && b.hProcess ? ended(b) : ~0u;
  if (!expect(!a_status && !b_status, "the writing processes: %#lx and %#lx", a_status, b_status))
    return verdict();
  auto files = archive_files(directory);
  if (!expect(files.size() == 2, "%zu archive files written, want one for each process", files.size()))
    return verdict();
  for (auto &file : files) {
    step(("a process with " + file + " moved away").c_str());
    std::string path = std::string(directory) + "\\" + file, away = path + ".away";
    if (!expect(MoveFileA(path.c_str(), away.c_str()), "%s moved away", file.c_str()))
      continue;
    expect(!run("read"), "the reading process without %s", file.c_str());
    // what the reading process wrote of its own goes too, so the next one reads only the two writers' files
    for (auto &written : archive_files(directory))
      if (std::find(files.begin(), files.end(), written) == files.end())
        DeleteFileA((std::string(directory) + "\\" + written).c_str());
    MoveFileA(away.c_str(), path.c_str());
  }
  return verdict();
}
