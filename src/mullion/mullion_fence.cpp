/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "mullion_fence.hpp"
#include "mullion_shared_texture.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include <array>
#include <mutex>
#include <string>
#include <vector>

namespace mullion {

Fence::Fence(WMT::Device device) : device_(device) {
  reset();
}

void
Fence::reset() {
  this->event_ = device_.newSharedEvent();
}

obj_handle_t
EventListener::Get() try {
  std::call_once(start_, [this] {
    // the listener is released by its run loop. create the thread first so it always has an owner.
    thread_ = mullion::thread([this] {
      ready_.wait(false, std::memory_order_acquire);
      if (listener_)
        SharedEventListener_start(listener_);
    });
    listener_ = SharedEventListener_create();
    ready_.store(true, std::memory_order_release);
    ready_.notify_one();
    if (!listener_) {
      thread_.join();
      ready_.store(false, std::memory_order_relaxed);
      throw std::bad_alloc();
    }
  });
  return listener_;
} catch (const std::bad_alloc &) {
  return NULL_OBJECT_HANDLE;
} catch (const MTLD3DError &) {
  return NULL_OBJECT_HANDLE;
}

EventListener::~EventListener() {
  if (thread_.joinable()) {
    if (!this_thread::isInModuleDetachment())
      SharedEventListener_destroy(listener_);
    thread_.join();
  }
}

#ifdef _WIN32


// a shared fence travels as an ordinary handle on any Wine: a file mapping whose contents name its event's mach port,
// which winemetal's bootstrap resolves in any process of the session, so duplicated and inherited handles reopen it.
// its tag refuses every other handle, as OpenSharedFence "only operates on fences" (ID3D11Device5::OpenSharedFence)
struct SharedFenceData {
  char tag[16];
  char mach_port_name[54];
};

static constexpr char shared_fence_tag[16] = "MULLION_fence";

bool
shareEvent(WMT::SharedEvent event, char (&name)[54]) {
  mach_port_t mach_port = event.createMachPort();
  if (!mach_port) {
    ERR("shareEvent: Failed to create mach port for shared fence");
    return false;
  }
  MakeUniqueSharedName(name);
  if (!WMTBootstrapRegister(name, event.handle, mach_port)) {
    ERR("shareEvent: Failed to register mach port for shared fence");
    return false;
  }
  return true;
}

// `name` among the session's objects (BaseNamedObjects), which `buffer` holds
static void
sessionName(const WCHAR *name, std::wstring &buffer, UNICODE_STRING &string, OBJECT_ATTRIBUTES &attributes) {
  DWORD session;
  ProcessIdToSessionId(GetCurrentProcessId(), &session);
  buffer = L"\\Sessions\\" + std::to_wstring(session) + L"\\BaseNamedObjects\\" + name;
  string.MaximumLength = string.Length = buffer.size() * sizeof(WCHAR);
  string.MaximumLength += sizeof(WCHAR);
  string.Buffer = buffer.data();
  attributes.ObjectName = &string;
}

namespace {

// a shared fence stays openable while the handle shareHandle made is open, as on Windows, even once its objects are
// released: its event, and with it its launchd name, is kept until that handle is closed. nothing tells a process that
// a handle was closed, so a thread looks at each kept handle once a second; a handle closed and made again for other
// data no longer maps this fence. the leak d3d12_shared_names bounds is a name that outlives its handle and objects.
// Windows keeps the fence while any handle to it is open: here a duplicate of that handle, in this process or another,
// or one opened by name, keeps it only while the handle shareHandle made is open too. a handle of our own would keep a
// named share's name after the program closed its last one, so a new share of that name would fail
struct RetainedSharedFence {
  HANDLE handle;
  WMT::Reference<WMT::SharedEvent> event;
  std::array<char, 54> name;
};

bool
sharedHandleAlive(const RetainedSharedFence &fence) {
  auto *data =
      static_cast<const SharedFenceData *>(MapViewOfFile(fence.handle, FILE_MAP_READ, 0, 0, sizeof(SharedFenceData)));
  if (!data)
    return false;
  bool alive = !memcmp(data->tag, shared_fence_tag, sizeof(shared_fence_tag)) &&
               !memcmp(data->mach_port_name, fence.name.data(), fence.name.size());
  UnmapViewOfFile(data);
  return alive;
}

struct Retained {
  std::mutex mutex;
  std::vector<RetainedSharedFence> fences;
  bool sweeping = false;
};

// never destroyed: the thread may still look at it while the process exits
Retained &
retained() {
  static auto *instance = new Retained;
  return *instance;
}

void
sweep() {
  env::setThreadName("mullion-shared-fences");
  auto &r = retained();
  for (bool sweeping = true; sweeping;) {
    Sleep(1000);
    std::lock_guard lock(r.mutex);
    std::erase_if(r.fences, [](const RetainedSharedFence &fence) { return !sharedHandleAlive(fence); });
    sweeping = r.sweeping = !r.fences.empty();
  }
}

// the thread runs this module's code, and a program may unload the DLL while a handle is open: from the first kept
// fence on, the module stays
bool
pinned() {
  static const bool pin = [] {
    HMODULE module;
    return GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&sweep),
        &module
    );
  }();
  return pin;
}

void
retainSharedFence(HANDLE handle, WMT::SharedEvent event, const char (&event_name)[54]) {
  if (!pinned()) {
    WARN("shareHandle: the fence opens only while one of its objects lives: its module cannot be kept loaded");
    return;
  }
  auto &r = retained();
  std::lock_guard lock(r.mutex);
  RetainedSharedFence fence{handle, WMT::Reference<WMT::SharedEvent>(event), {}};
  memcpy(fence.name.data(), event_name, fence.name.size());
  r.fences.push_back(std::move(fence));
  if (r.sweeping)
    return;
  try {
    mullion::thread(sweep).detach();
    r.sweeping = true;
  } catch (const MTLD3DError &) {
    WARN("shareHandle: the fence opens only while one of its objects lives: no thread to look at its handle");
    r.fences.pop_back();
  }
}

} // namespace

HRESULT
shareHandle(
    WMT::SharedEvent event, const char (&event_name)[54], const SECURITY_ATTRIBUTES *attributes, const WCHAR *name,
    HANDLE *handle
) {
  if (name && wcslen(name) > MAX_PATH)
    return DXGI_ERROR_INVALID_CALL;
  HANDLE mapping = CreateFileMappingW(
      INVALID_HANDLE_VALUE, const_cast<SECURITY_ATTRIBUTES *>(attributes), PAGE_READWRITE, 0, sizeof(SharedFenceData),
      name
  );
  if (!mapping) {
    ERR("shareHandle: Failed to create shared handle: ", GetLastError());
    return E_FAIL;
  }
  // "If Name matches the name of an existing resource, CreateSharedHandle fails with DXGI_ERROR_NAME_ALREADY_EXISTS"
  // (ID3D12Device::CreateSharedHandle)
  if (name && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(mapping);
    return DXGI_ERROR_NAME_ALREADY_EXISTS;
  }
  auto data = static_cast<SharedFenceData *>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(SharedFenceData)));
  if (!data) {
    ERR("shareHandle: Failed to write shared handle: ", GetLastError());
    CloseHandle(mapping);
    return E_FAIL;
  }
  memcpy(data->tag, shared_fence_tag, sizeof(shared_fence_tag));
  memcpy(data->mach_port_name, event_name, sizeof(event_name));
  UnmapViewOfFile(data);
  *handle = mapping;
  retainSharedFence(mapping, event, event_name);
  return S_OK;
}

WMT::Reference<WMT::SharedEvent>
openSharedEvent(WMT::Device mtl, HANDLE handle, char (&event_name)[54]) {
  auto data = handle ? static_cast<const SharedFenceData *>(
                           MapViewOfFile(handle, FILE_MAP_READ, 0, 0, sizeof(SharedFenceData))
                       )
                     : nullptr;
  if (!data) {
    WARN("openSharedEvent: handle is not a shared fence");
    return {};
  }
  bool fence = !memcmp(data->tag, shared_fence_tag, sizeof(shared_fence_tag));
  memcpy(event_name, data->mach_port_name, sizeof(event_name));
  UnmapViewOfFile(data);
  if (!fence || event_name[sizeof(event_name) - 1]) {
    WARN("openSharedEvent: handle is not a shared fence");
    return {};
  }
  mach_port_t mach_port;
  if (!WMTBootstrapLookUp(event_name, &mach_port)) {
    ERR("openSharedEvent: Failed to look up mach port");
    return {};
  }
  WMT::SharedNameHold hold(event_name);
  auto event = mtl.newSharedEventWithMachPort(mach_port);
  hold.keep(event.handle);
  return event;
}

HRESULT
openHandleByName(const WCHAR *name, DWORD access, HANDLE *handle) {
  // shared names are found in any case: Wine's win32u d3dkmt test, which runs on Windows, opens a resource by its
  // lower-case name. OpenFileMappingW would compare them as they are
  static auto open_section = reinterpret_cast<NTSTATUS(WINAPI *)(HANDLE *, ACCESS_MASK, const OBJECT_ATTRIBUTES *)>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenSection")
  );
  OBJECT_ATTRIBUTES attr = {};
  attr.Length = sizeof(attr);
  attr.Attributes = OBJ_CASE_INSENSITIVE;
  std::wstring buffer;
  UNICODE_STRING name_str;
  sessionName(name, buffer, name_str, attr);
  if (open_section(handle, access, &attr)) {
    WARN(str::format("openHandleByName: Failed to open shared handle: ", name));
    return E_INVALIDARG;
  }
  return S_OK;
}

#endif

}; // namespace mullion