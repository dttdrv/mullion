// contract: the release of the application's last reference to a device returns 0, whatever Mullion still compiles for
// itself. "IUnknown::Release ... Returns the new reference count." (Microsoft Learn, IUnknown::Release)
// https://learn.microsoft.com/en-us/windows/win32/api/unknwn/nf-unknwn-iunknown-release
// vkd3d-proton ends each test with that check ("ID3D12Device has %u references left.", tests/d3d12_*.c). a pipeline
// drawn 256 times in a row with the same root constants has one made on a compile thread with them folded in
// (MTLD3D12PipelineState::Specialized), which is no object of the application's.
// - a pipeline draws the same before and after it is specialized, and is specialized while the application holds it.
//   the device has as many references after as before;
// - with the compile threads held back, a pipeline is drawn until its specialization is queued. the releases of the
//   pipeline and the device return 0, and the device is destroyed: nothing queued holds it;
// - with specializations queued so and the threads let go, the pipelines and the device are released as one is under
//   way. the releases return 0 without waiting for it, and the device is destroyed once it has ended;
// - with the threads running, several threads draw pipelines of their own that often and release them, at once or some
//   milliseconds later, when specializations are queued, under way or made. the release of the device then returns 0,
//   and the device is destroyed once the compile under way has ended, if one was;
// - a device made after that draws.
#include "d3d12_test.hpp"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>
#include <tlhelp32.h>

static const char hlsl[] = R"hlsl(
cbuffer C : register(b0) { uint value; };
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
// what the constant decides is folded in a specialized pipeline
uint ps() : SV_Target {
  uint sum = K;
  for (uint i = 0; i < (value & 7); i++)
    sum = sum * 3 + value;
  return sum;
}
// takes the compiler long, with the constant folded in too: all of it depends on the pixel
uint slow(float4 position : SV_Position) : SV_Target {
  uint sum = uint(position.x) + K;
  [unroll] for (uint i = 0; i < 500; i++)
    sum = (sum ^ (sum >> 13)) * (2 * i + 3) + value;
  return sum;
}
)hlsl";

constexpr UINT kDraws = 300, kThreads = 4, kEach = 4, kRounds = 8, kTries = 20, kValue = 486;

static UINT
drawn(UINT k) {
  UINT sum = k;
  for (UINT i = 0; i < (kValue & 7); i++)
    sum = sum * 3 + kValue;
  return sum;
}

// by `slow`, at the left edge
static UINT
drawn_slow(UINT k) {
  UINT sum = k;
  for (UINT i = 0; i < 500; i++)
    sum = (sum ^ (sum >> 13)) * (2 * i + 3) + kValue;
  return sum;
}

static void STDMETHODCALLTYPE
destroyed(void *ends) {
  ++*static_cast<std::atomic<UINT> *>(ends);
}

// whether a log in `folder` says that a pipeline was specialized
static bool
specialized(const std::string &folder) {
  std::error_code error;
  for (auto &file : std::filesystem::directory_iterator(folder, error)) {
    std::ifstream stream(file.path());
    std::string text(std::istreambuf_iterator<char>(stream), {});
    if (text.find("pipelines specialized on their root constants") != std::string::npos)
      return true;
  }
  return false;
}

// a device, a root signature of one constant, and pipelines of it
struct Scene {
  // how often the device was destroyed. never freed: a device that wrongly lives on may end after its scene
  std::atomic<UINT> &ends = *new std::atomic<UINT>(0);
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12RootSignature> rs;
  std::string vs;

  HRESULT
  make(Compiler &compiler) {
    vs = compiler.compile(hlsl, "vs", "vs", {"K=0"});
    HRESULT hr = make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    ComPtr<ID3DDestructionNotifier> notifier;
    if (FAILED(hr) || FAILED(hr = device.As(&notifier)) ||
        FAILED(hr = notifier->RegisterDestructionCallback(destroyed, &ends, nullptr)))
      return hr;
    D3D12_ROOT_PARAMETER constant{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
    constant.Constants.Num32BitValues = 1;
    rs = root_signature(device.Get(), {1, &constant});
    return rs && !vs.empty() ? S_OK : E_FAIL;
  }

  ComPtr<ID3D12PipelineState>
  pipeline(const std::string &ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.pRootSignature = rs.Get(), .VS = bytecode(vs), .PS = bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> made;
    device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made));
    return made;
  }

  // draws with `pipeline` `times` times, with objects released before it returns, and checks a texel
  bool
  draw(ID3D12PipelineState *pipeline, UINT times, UINT want) {
    UINT got = 0;
    HRESULT hr = record(pipeline, times, got);
    return expect(SUCCEEDED(hr) && got == want, "%u draws returned %#lx and wrote %u, want %u", times, hr, got, want);
  }

  HRESULT
  record(ID3D12PipelineState *pipeline, UINT times, UINT &got) {
    HRESULT hr;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}};
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12DescriptorHeap> rtvs;
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(
            hr = device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
            )
        ) ||
        FAILED(hr = device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs))) ||
        FAILED(hr = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
        FAILED(hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(
            hr = device->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)
            )
        ))
      return hr;
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT rows;
    UINT64 size;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &rows, nullptr, nullptr, &size);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_VIEWPORT viewport{0, 0, 4, 4, 0, 1};
    D3D12_RECT scissor{0, 0, 4, 4};
    const float zero[4] = {};
    list->ClearRenderTargetView(rtv, zero, 0, nullptr);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetGraphicsRootSignature(rs.Get());
    list->SetPipelineState(pipeline);
    list->SetGraphicsRoot32BitConstant(0, kValue, 0);
    for (UINT i = 0; i < times; i++)
      list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.PlacedFootprint = rows;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (FAILED(hr = submit(device.Get(), queue.Get(), list.Get())))
      return hr;
    UINT *texel;
    if (FAILED(hr = readback->Map(0, nullptr, (void **)&texel)))
      return hr;
    got = *texel;
    readback->Unmap(0, nullptr);
    return S_OK;
  }

  ULONG
  references() {
    device->AddRef();
    return device->Release();
  }

  // how often the device was destroyed, once it was or a minute has passed
  UINT
  wait_for_end() {
    for (unsigned waited = 0; !ends.load() && waited < 60000; waited += 10)
      Sleep(10);
    return ends.load();
  }

  // the application's last references: the root signature's and then the device's
  void
  release() {
    ULONG left = rs.Detach()->Release();
    expect(left == 0, "the last release of the root signature left %lu references", left);
    left = device.Detach()->Release();
    expect(left == 0, "the last release of the device left %lu references", left);
  }
};

// the compile threads, suspended until this ends or lets them go. they are the process's only threads below normal
// priority, and each waits for a job when none is below that one: a specialization runs there. only a compile thread
// that takes a job starts another one (DeferredPipeline), which has a moment to take its priority
struct HeldBack {
  std::vector<HANDLE> threads;

  HeldBack() {
    size_t before = 0;
    for (unsigned waited = 0; waited < 20000; waited += 100) {
      const bool idle = find();
      if (idle && !threads.empty() && threads.size() == before)
        break;
      before = idle ? threads.size() : 0;
      close();
      Sleep(100);
    }
    expect(!threads.empty(), "no compile thread waits for a job, or one never ends its own");
    for (auto thread : threads)
      expect(SuspendThread(thread) != ~0u, "a compile thread is suspended");
  }

  ~HeldBack() {
    let_go();
    close();
  }

  void
  let_go() {
    for (auto thread : threads)
      ResumeThread(thread);
  }

  // whether one of them, let go, makes a specialized pipeline: only that has it at the lowest priority
  bool
  specializing() {
    for (auto thread : threads)
      if (GetThreadPriority(thread) == THREAD_PRIORITY_LOWEST)
        return true;
    return false;
  }

  // the threads at the compile threads' priority; whether none makes a specialized pipeline
  bool
  find() {
    bool idle = true;
    auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{sizeof(entry)};
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
      if (entry.th32OwnerProcessID != GetCurrentProcessId())
        continue;
      auto thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
      idle &= !thread || GetThreadPriority(thread) != THREAD_PRIORITY_LOWEST;
      if (thread && GetThreadPriority(thread) == THREAD_PRIORITY_BELOW_NORMAL)
        threads.push_back(thread);
      else if (thread)
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    return idle;
  }

  void
  close() {
    for (auto thread : threads)
      CloseHandle(thread);
    threads.clear();
  }
};

static int
references(Compiler &compiler, const std::string &logs) {
  auto shader = [&](UINT k) { return compiler.compile(hlsl, "ps", "ps", {"K=" + std::to_string(k)}); };
  {
    Scene scene;
    CHECK(scene.make(compiler));
    step("a pipeline drawn until it is specialized, and then with that one");
    auto first = scene.pipeline(shader(1)), second = scene.pipeline(shader(2));
    if (!expect(first && second, "two pipelines made"))
      return verdict();
    // each once, so that nothing of their own is still compiled
    scene.draw(first.Get(), 1, drawn(1));
    scene.draw(second.Get(), 1, drawn(2));
    const ULONG before = scene.references();
    scene.draw(first.Get(), kDraws, drawn(1));
    unsigned waited = 0;
    for (; !specialized(logs) && waited < 60000; waited += 50)
      Sleep(50);
    expect(waited < 60000, "the pipeline was not specialized within %u ms", waited);
    scene.draw(first.Get(), kDraws, drawn(1));
    const ULONG after = scene.references();
    expect(after == before, "the device has %lu references with the pipeline specialized, had %lu", after, before);

    step("the device released with a specialization queued and the compile threads held back");
    first.Reset();
    HeldBack held;
    scene.draw(second.Get(), kDraws, drawn(2));
    const ULONG left = second.Detach()->Release();
    expect(left == 0, "the last release of the pipeline left %lu references", left);
    scene.release();
    const UINT ended = scene.ends.load();
    expect(ended == 1, "the last release returned with the device destroyed %u times, want once", ended);
  }

  step("the pipelines and the device released with a specialization under way");
  bool under_way = false;
  // a compile thread takes its priority just before the job begins, which a release then still drops, and the compile
  // may end before the last release does. so each attempt releases a tenth of a millisecond later than the one before,
  // and the pipeline whose job is first last
  for (UINT attempt = 0; attempt < kTries && !under_way; attempt++) {
    Scene scene;
    CHECK(scene.make(compiler));
    std::vector<ComPtr<ID3D12PipelineState>> pipelines;
    for (UINT i = 0; i < kEach; i++) {
      const UINT k = 1000 + attempt * kEach + i;
      pipelines.push_back(scene.pipeline(compiler.compile(hlsl, "slow", "ps", {"K=" + std::to_string(k)})));
      if (!expect(pipelines.back(), "a pipeline made"))
        return verdict();
      scene.draw(pipelines.back().Get(), 1, drawn_slow(k));
    }
    HeldBack held;
    for (UINT i = 0; i < kEach; i++)
      scene.draw(pipelines[i].Get(), kDraws, drawn_slow(1000 + attempt * kEach + i));
    held.let_go();
    const auto begin = GetTickCount64();
    while (!held.specializing() && GetTickCount64() - begin < 10000)
      SwitchToThread();
    LARGE_INTEGER frequency, seen, now;
    QueryPerformanceFrequency(&frequency), QueryPerformanceCounter(&seen);
    do
      QueryPerformanceCounter(&now);
    while ((now.QuadPart - seen.QuadPart) * 10000 < frequency.QuadPart * attempt);
    ULONG left = 0;
    for (; !pipelines.empty(); pipelines.pop_back())
      left += pipelines.back().Detach()->Release();
    expect(left == 0, "the last releases of the pipelines left %lu references", left);
    scene.release();
    under_way = !scene.ends.load();
    const UINT ended = scene.wait_for_end();
    expect(ended == 1, "the device was destroyed %u times, want once", ended);
    printf(
        "observed: attempt %u, the device was destroyed %s\n", attempt,
        under_way ? "as the compile under way ended" : "by its last release"
    );
  }
  expect(
      under_way, "none of %u devices outlived its last release: it waits for the compile, or none was under way", kTries
  );

  for (UINT round = 0; round < kRounds; round++) {
    // not at all, then 1 to 64 ms
    const UINT delay = round ? 1u << (round - 1) : 0;
    step("round %u: the device released %u ms after the last draws, with the compile threads running", round, delay);
    std::vector<std::string> shaders;
    for (UINT i = 0; i < kThreads * kEach; i++)
      shaders.push_back(shader(100 + round * 100 + i));
    Scene scene;
    CHECK(scene.make(compiler));
    std::atomic<UINT> wrong = 0;
    std::vector<ComPtr<ID3D12PipelineState>> pipelines(shaders.size());
    auto each = [&](auto use) {
      std::vector<std::thread> threads;
      for (UINT t = 0; t < kThreads; t++)
        threads.emplace_back([&, t] {
          for (UINT i = t * kEach; i < (t + 1) * kEach; i++)
            wrong += !use(i);
        });
      for (auto &thread : threads)
        thread.join();
    };
    each([&](UINT i) {
      UINT got = 0;
      pipelines[i] = scene.pipeline(shaders[i]);
      return pipelines[i] && SUCCEEDED(scene.record(pipelines[i].Get(), kDraws, got)) &&
             got == drawn(100 + round * 100 + i);
    });
    expect(!wrong.load(), "%u of %zu pipelines failed or drew another value", wrong.load(), pipelines.size());
    Sleep(delay);
    each([&](UINT i) { return !pipelines[i] || !pipelines[i].Detach()->Release(); });
    expect(!wrong.load(), "%u of %zu pipelines failed or had references left", wrong.load(), pipelines.size());
    scene.release();
    const bool at_once = scene.ends.load();
    const UINT ended = scene.wait_for_end();
    expect(ended == 1, "the device was destroyed %u times, want once", ended);
    printf(
        "observed: the device was destroyed %s\n", at_once ? "by its last release" : "as the compile under way ended"
    );
  }

  step("a device made after them");
  Scene scene;
  CHECK(scene.make(compiler));
  auto last = scene.pipeline(shader(3));
  if (expect(last, "a pipeline made"))
    scene.draw(last.Get(), kDraws, drawn(3));
  last.Reset();
  scene.release();
  return verdict();
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  if (argc > 3 && !strcmp(argv[2], "child"))
    return references(compiler, argv[3]);

  // a process with a log and an empty shader cache of its own, set before it loads the library
  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  WCHAR wide[MAX_PATH];
  GetModuleFileNameA(nullptr, exe, sizeof(exe));
  GetTempPathA(sizeof(temporary), temporary);
  auto unix_name =
      (char *(__cdecl *)(const WCHAR *))GetProcAddress(GetModuleHandleA("kernel32"), "wine_get_unix_file_name");
  if (!temporary_directory(temporary, "sr", directory) ||
      !MultiByteToWideChar(CP_ACP, 0, directory, -1, wide, MAX_PATH))
    return printf("failed: no temporary directory\n"), 1;
  const std::string folder = directory, logs = folder + "\\logs";
  if (!CreateDirectoryA(logs.c_str(), nullptr))
    return printf("failed: no log directory\n"), 1;
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "1");
  SetEnvironmentVariableA("MULLION_SHADER_CACHE_PATH", unix_name(wide));
  SetEnvironmentVariableA("MULLION_LOG_PATH", logs.c_str());
  SetEnvironmentVariableA("MULLION_LOG_LEVEL", "warn");
  SetEnvironmentVariableA("MULLION_D3D12_DEFER_PIPELINES", nullptr);
  std::string command = std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " child \"" + logs + "\"";
  STARTUPINFOA startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  DWORD status = ~0u;
  if (CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
    if (WaitForSingleObject(process.hProcess, 500000) != WAIT_OBJECT_0)
      TerminateProcess(process.hProcess, ~0u), WaitForSingleObject(process.hProcess, 60000);
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread), CloseHandle(process.hProcess);
  }
  expect(!status, "the process that draws exited %lu", status);
  std::error_code error;
  std::filesystem::remove_all(folder, error);
  return verdict();
}
