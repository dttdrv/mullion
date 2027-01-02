// contract: a device's reference count is the application's, its references to the device and to the objects it made
// of it, so that the release of its last one returns 0. "IUnknown::Release ... Returns the new reference count."
// (Microsoft Learn, IUnknown::Release)
// https://learn.microsoft.com/en-us/windows/win32/api/unknwn/nf-unknwn-iunknown-release
// vkd3d-proton ends each test with that check ("ID3D12Device has %u references left.", tests/d3d12_*.c). the pipeline
// replay (d3d12_pipeline_replay.cpp) makes the pipelines an earlier process recorded again, on threads of its own, from
// when a process's first device is made: neither the threads nor what they make are the application's references.
// a child process records kPipelines pipelines, whose archive files are then removed, so that the replay makes them
// again; a second child reads the count as the replay starts, releases the device, and makes another: none exists
// once the application released it ("If a Direct3D 12 device already exists in the current process for a given
// adapter, then a subsequent call to D3D12CreateDevice returns the existing device", D3D12CreateDevice, Remarks), and
// the new one goes on with what the first device's threads left, which takes each recorded pipeline once: made, failed
// or marked, where the archive has it. the last release destroys the device before it returns, as RegisterDestructionCallback's callback shows: no replay
// thread is left in a compile of it then, which the end of the process would cut short. the releases' times are
// printed, with the replay running and once it ended
#include "d3d12_test.hpp"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
float4 ps() : SV_Target { return float4(K / 1024.0, 0, 0, 1); }
)hlsl";

constexpr unsigned kPipelines = 64;
static const char kEnded[] = "pipeline replay: made ", kChecking[] = "pipeline replay: checking ",
                  kWaited[] = "pipeline replay: the device's last release waited ";

// a process that records the pipelines: its store is written as it ends
static int
record(Compiler &compiler) {
  auto vs = compiler.compile(hlsl, "vs", "vs", {"K=0"});
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {});
  if (!expect(!vs.empty() && rs, "vertex shader and root signature made"))
    return verdict();
  for (unsigned i = 0; i < kPipelines; i++) {
    auto ps = compiler.compile(hlsl, "ps", "ps", {"K=" + std::to_string(i)});
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.pRootSignature = rs.Get(), .VS = bytecode(vs), .PS = bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    if (!expect(
            !ps.empty() && SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))),
            "pipeline %u made", i
        ))
      break;
  }
  return verdict();
}

// what follows `prefix` on each line of the logs in `folder` that has it, in the order written
static std::vector<std::string>
lines(const std::string &folder, const char *prefix) {
  std::vector<std::string> found;
  std::error_code error;
  for (auto &file : std::filesystem::directory_iterator(folder, error)) {
    if (file.path().extension() != ".log")
      continue;
    std::ifstream stream(file.path());
    std::string text(std::istreambuf_iterator<char>(stream), {});
    for (size_t at = 0; (at = text.find(prefix, at)) != std::string::npos;) {
      at += strlen(prefix);
      found.push_back(text.substr(at, text.find('\n', at) - at));
    }
  }
  return found;
}

// what follows the replay's last line, empty before it is written
static std::string
ended(const std::string &folder) {
  auto found = lines(folder, kEnded);
  return found.empty() ? std::string() : found.front();
}

static double
milliseconds(LARGE_INTEGER from) {
  LARGE_INTEGER now, frequency;
  QueryPerformanceCounter(&now), QueryPerformanceFrequency(&frequency);
  return (now.QuadPart - from.QuadPart) * 1000.0 / frequency.QuadPart;
}

// the device's count, as the application's AddRef and Release of a reference of its own return it
static ULONG
count(ID3D12Device *device) {
  device->AddRef();
  return device->Release();
}

static void STDMETHODCALLTYPE
destroyed(void *data) {
  ++*static_cast<std::atomic<UINT> *>(data);
}

static int
replay(const std::string &logs) {
  ComPtr<ID3D12Device> device;
  step("the first device, as the replay starts");
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ULONG got = count(device.Get());
  expect(got == 1, "the device has %lu references, want the application's one", got);
  auto rs = root_signature(device.Get(), {});
  got = count(device.Get());
  expect(got == 2, "with a root signature the device has %lu references, want 2", got);
  rs.Reset();
  std::atomic<UINT> calls = 0;
  {
    ComPtr<ID3DDestructionNotifier> notifier;
    CHECK(device.As(&notifier));
    CHECK(notifier->RegisterDestructionCallback(destroyed, &calls, nullptr));
  }
  LARGE_INTEGER start;
  QueryPerformanceCounter(&start);
  got = device.Detach()->Release();
  double took = milliseconds(start);
  expect(got == 0, "the application's last release left %lu references", got);
  expect(calls.load() == 1, "the last release returned with the device destroyed %u times, want once", calls.load());
  bool replayed = !ended(logs).empty();
  auto waits = lines(logs, kWaited);
  printf(
      "observed: the first device's last release took %.1f ms, %s, waited %s\n", took,
      replayed ? "the replay had ended" : "with the replay running", waits.empty() ? "for none" : waits[0].c_str()
  );

  step("a device made after the application released the first");
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  // the threads the release waited for take no pipeline after it, and the new device starts on what they left
  auto checks = lines(logs, kChecking);
  unsigned left = 0, all = 0;
  bool resumed = replayed
                     ? expect(checks.size() == 1, "the replay had ended, yet %zu devices started it", checks.size())
                     : expect(
                           checks.size() == 2 && sscanf(checks[1].c_str(), "%u of %u", &left, &all) == 2 && left &&
                               left <= kPipelines && all == kPipelines,
                           "the second device's replay began with \"%s\", want the pipelines the first left of %u",
                           checks.size() == 2 ? checks[1].c_str() : "no line", kPipelines
                       );
  // a replay that did not go on never writes its last line
  std::string line;
  for (unsigned waited = 0; resumed && (line = ended(logs)).empty() && waited < 120000; waited += 100) {
    got = count(device.Get());
    if (!expect(got == 1, "after %u ms the device has %lu references, want the application's one", waited, got))
      break;
    Sleep(100);
  }
  if (line.empty())
    line = ended(logs);
  unsigned long long made = 0, failed = 0, marked = 0;
  expect(
      sscanf(line.c_str(), "%llu pipelines, %llu failed, %llu already marked", &made, &failed, &marked) == 3 && made &&
          !failed && made + marked + failed == kPipelines,
      "the replay ended with \"%s\", want %u pipelines taken once", line.empty() ? "no last line" : line.c_str(),
      kPipelines
  );
  QueryPerformanceCounter(&start);
  got = device.Detach()->Release();
  took = milliseconds(start);
  expect(got == 0, "the application's last release left %lu references", got);
  printf("observed: the second device's last release, the replay ended, took %.1f ms\n", took);
  return verdict();
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  if (argc > 4 && !strcmp(argv[2], "child"))
    return !strcmp(argv[3], "record") ? record(compiler) : replay(argv[4]);

  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  WCHAR wide[MAX_PATH];
  GetModuleFileNameA(nullptr, exe, sizeof(exe));
  GetTempPathA(sizeof(temporary), temporary);
  auto unix_name =
      (char *(__cdecl *)(const WCHAR *))GetProcAddress(GetModuleHandleA("kernel32"), "wine_get_unix_file_name");
  if (!temporary_directory(temporary, "rr", directory) ||
      !MultiByteToWideChar(CP_ACP, 0, directory, -1, wide, MAX_PATH))
    return printf("failed: no temporary directory\n"), 1;
  const std::string folder = directory, logs = folder + "\\logs";
  if (!CreateDirectoryA(logs.c_str(), nullptr))
    return printf("failed: no log directory\n"), 1;
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "1");
  SetEnvironmentVariableA("MULLION_SHADER_CACHE_PATH", unix_name(wide));
  auto run = [&](const char *mode) {
    std::string command =
        std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " child " + mode + " \"" + logs + "\"";
    STARTUPINFOA startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    DWORD status = ~0u;
    if (!CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
      return status;
    if (WaitForSingleObject(process.hProcess, 300000) != WAIT_OBJECT_0)
      TerminateProcess(process.hProcess, ~0u), WaitForSingleObject(process.hProcess, 60000);
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread), CloseHandle(process.hProcess);
    return status;
  };

  step("a process records %u pipelines", kPipelines);
  DWORD status = run("record");
  if (!expect(!status, "the recording process exited %lu", status))
    return verdict();
  // without the archive's files the replay makes each pipeline: it skips those an archive it opened holds
  std::error_code error;
  for (auto &file : std::filesystem::directory_iterator(folder, error))
    if (file.path().filename().string().starts_with("pipelines_"))
      std::filesystem::remove(file.path(), error);

  step("a process whose devices the replay runs on");
  SetEnvironmentVariableA("MULLION_LOG_PATH", logs.c_str());
  SetEnvironmentVariableA("MULLION_LOG_LEVEL", "warn");
  status = run("replay");
  expect(!status, "the replaying process exited %lu", status);
  std::filesystem::remove_all(folder, error);
  return verdict();
}
