// D3D12 windowed flip model, IDXGISwapChain::Present, SyncInterval:
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present
// Mullion's profile must record drawable acquisition even at interval zero. DXGI promises no minimum wait.
#include "d3d12_test.hpp"
#include <dxgi1_4.h>
#include <bit>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>

static constexpr UINT frames = 8;

static int
present(HWND window) {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<IDXGIFactory4> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  DXGI_SWAP_CHAIN_DESC1 desc{};
  desc.Width = desc.Height = 64;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> chain;
  CHECK(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &chain));
  ComPtr<IDXGISwapChain3> swapchain;
  CHECK(chain.As(&swapchain));
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
  heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  heap_desc.NumDescriptors = 1;
  ComPtr<ID3D12DescriptorHeap> heap;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
  ComPtr<ID3D12Fence> fence;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  for (UINT i = 0; i < frames; i++) {
    step("frame %u", i);
    if (i) {
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
    }
    ComPtr<ID3D12Resource> back;
    CHECK(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)));
    device->CreateRenderTargetView(back.Get(), nullptr, rtv);
    transition(list.Get(), back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float color[] = {float(i) / frames, 0, 0, 1};
    list->ClearRenderTargetView(rtv, color, 0, nullptr);
    transition(list.Get(), back.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    CHECK(list->Close());
    ID3D12CommandList *commands[] = {list.Get()};
    queue->ExecuteCommandLists(1, commands);
    CHECK(swapchain->Present(0, 0));
    CHECK(queue->Signal(fence.Get(), i + 1));
    CHECK(fence->SetEventOnCompletion(i + 1, nullptr));
    CHECK(device->GetDeviceRemovedReason());
  }
  return 0;
}

static int
child(const char *directory) {
  std::thread([] {
    Sleep(60000);
    printf("failed: did not finish within 60 s\n");
    ExitProcess(1);
  }).detach();
  // the bridge names the profile after the Unix process, whose id differs from Wine's
  auto bridge = LoadLibraryA("winemetal.dll");
  if (!expect(bridge != nullptr, "could not load winemetal"))
    return verdict();
  auto write = std::bit_cast<UINT (*)(const char *, const char *, UINT64)>(GetProcAddress(bridge, "WMTDiagWrite"));
  UINT pid = write ? write(nullptr, nullptr, 0) : 0;
  FreeLibrary(bridge);
  if (!expect(pid != 0, "no Unix process id"))
    return verdict();
  std::ofstream(std::string(directory) + "\\pid") << pid;
  WNDCLASSA wc{};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.lpszClassName = "d3d12_drawable_profile";
  if (!expect(RegisterClassA(&wc) != 0, "could not register window class"))
    return verdict();
  HWND window = CreateWindowA(
      wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 160, 160, nullptr, nullptr,
      wc.hInstance, nullptr
  );
  if (!expect(window != nullptr, "could not create window"))
    return verdict();
  int result = present(window);
  DestroyWindow(window);
  return result;
}

static UINT64
now() {
  LARGE_INTEGER ticks, frequency;
  QueryPerformanceCounter(&ticks);
  QueryPerformanceFrequency(&frequency);
  const UINT64 t = ticks.QuadPart, f = frequency.QuadPart;
  return t / f * 1'000'000'000 + t % f * 1'000'000'000 / f;
}

static bool
valid(std::string_view fields, UINT64 began, UINT64 ended) {
  DWORD thread = 0;
  UINT64 start = 0, duration = 0;
  auto cursor = fields.data();
  auto end = cursor + fields.size();
  auto read = [&](auto &value) {
    auto parsed = std::from_chars(cursor, end, value);
    cursor = parsed.ptr;
    return parsed.ec == std::errc{};
  };
  return read(thread) && thread && cursor != end && *cursor++ == '\t' && read(start) && cursor != end &&
         *cursor++ == '\t' && read(duration) && cursor == end && start && began <= start && start <= ended &&
         duration <= ended - start;
}

static void
check_profile(const std::filesystem::path &directory, UINT64 began, UINT64 ended) {
  UINT pid = 0;
  std::ifstream(directory / "pid") >> pid;
  if (!expect(pid != 0, "missing child pid"))
    return;
  std::ifstream file(directory / ("mullion-" + std::to_string(pid) + ".diag"));
  if (!expect(file.is_open(), "missing profile for process %u", pid))
    return;
  constexpr std::string_view prefix = "span\tdrawable\t\t";
  UINT count = 0;
  std::string line;
  while (std::getline(file, line)) {
    if (!line.starts_with("span\tdrawable\t"))
      continue;
    if (expect(
            line.starts_with(prefix) && valid(std::string_view(line).substr(prefix.size()), began, ended),
            "invalid drawable span: %s", line.c_str()
        ))
      count++;
  }
  expect(file.eof() && !file.bad(), "reading the profile failed");
  expect(count >= frames, "%u drawable spans for %u presents", count, frames);
}

static void
run(const char *directory, bool &skipped) {
  char exe[MAX_PATH];
  DWORD size = GetModuleFileNameA(nullptr, exe, sizeof(exe));
  if (!expect(size && size < sizeof(exe), "missing executable path"))
    return;
  auto unix_name = std::bit_cast<char *(__cdecl *)(const WCHAR *)>(
      GetProcAddress(GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name")
  );
  WCHAR wide[MAX_PATH];
  if (!expect(unix_name && MultiByteToWideChar(CP_ACP, 0, directory, -1, wide, MAX_PATH), "Wine path unavailable"))
    return;
  char *path = unix_name(wide);
  if (!expect(path != nullptr, "Wine path conversion failed"))
    return;
  BOOL configured =
      SetEnvironmentVariableA("MULLION_DIAG_PATH", path) && SetEnvironmentVariableA("MULLION_DIAG", "profile");
  HeapFree(GetProcessHeap(), 0, path);
  if (!expect(configured, "could not enable profiling"))
    return;
  std::string command = std::string("\"") + exe + "\" child \"" + directory + "\"";
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  auto began = now();
  if (!expect(
          CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
          "child did not start"
      ))
    return;
  CloseHandle(process.hThread);
  DWORD waited = WaitForSingleObject(process.hProcess, 65000);
  if (waited != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 5000);
  }
  auto ended = now();
  DWORD status = 1;
  BOOL exited = GetExitCodeProcess(process.hProcess, &status);
  CloseHandle(process.hProcess);
  skipped = waited == WAIT_OBJECT_0 && exited && status == 77;
  if (skipped)
    return;
  if (expect(waited == WAIT_OBJECT_0 && exited && status == 0, "child ended with %lu after wait %lu", status, waited))
    check_profile(directory, began, ended);
}

int
main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "child"))
    return child(argv[2]);
  char temporary[MAX_PATH], directory[MAX_PATH];
  DWORD size = GetTempPathA(sizeof(temporary), temporary);
  if (!expect(
          size && size < sizeof(temporary) && temporary_directory(temporary, "drw", directory), "no temporary directory"
      ))
    return verdict();
  bool skipped = false;
  run(directory, skipped);
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  if (!expect(!error, "could not remove profile directory: %s", error.message().c_str()))
    return verdict();
  return skipped ? 77 : verdict();
}
