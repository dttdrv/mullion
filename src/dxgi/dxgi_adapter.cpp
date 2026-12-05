#include <atomic>
#include "mullion_memory.hpp"
#include <algorithm>
#include <bit>
#include <limits>
#include <map>
#include <mutex>
#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "dxgi_options.hpp"
#include "util_string.hpp"
#include "thread.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "wsi_monitor.hpp"
#include "dxgi_interfaces.h"
#include "dxgi_object.hpp"
#include "d3d10_1.h"
#include "Metal.hpp"

namespace mullion {

const GUID kWineDXGIAdapterUUID = {0x17399d75,
                                   0x964e,
                                   0x4c03,
                                   {0x99, 0xf8, 0x9d, 0x4f, 0xd1, 0x96, 0xdd, 0x62}};

Com<IDXGIOutput> CreateOutput(IMTLDXGIAdapter *pAadapter, HMONITOR monitor, DxgiOptions &options);

LUID GetAdapterLuid(WMT::Device device) {
#ifdef _WIN32
  // one Metal device makes Wine's primary display an unambiguous match (D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME).
  if (WMT::CopyAllDevices().count() == 1) {
    auto gdi = GetModuleHandleA("gdi32.dll");
    auto open_adapter = gdi ? reinterpret_cast<NTSTATUS(WINAPI *)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *)>(
                                  GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName"))
                            : nullptr;
    D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open = {};
    if (open_adapter && wsi::getDisplayName(wsi::getDefaultMonitor(), open.DeviceName) && !open_adapter(&open)) {
      D3DKMT_CLOSEADAPTER close = {};
      close.hAdapter = open.hAdapter;
      if (D3DKMTCloseAdapter(&close))
        WARN("Failed to close D3DKMT identity query adapter");
      return open.AdapterLuid;
    }
  }
#endif
  WARN("Wine adapter identity unavailable; using Metal registry ID");
  // without a host mapping, keep distinct Metal devices distinct, in MoltenVK's byte order.
  return std::bit_cast<LUID>(__builtin_bswap64(device.registryID()));
}

// what an adapter reports of its Metal device before the configuration: the LUID, the GPU's name and the working set
// Metal recommends. none of them changes while the process runs, and a factory makes a new adapter at every
// enumeration, so they are found once for each device
struct DeviceIdentity {
  LUID luid;
  WCHAR name[sizeof(DXGI_ADAPTER_DESC3::Description) / sizeof(WCHAR)];
  uint64_t memory;
};

static DeviceIdentity
IdentityOf(WMT::Device device) {
  static mullion::mutex mutex;
  static std::map<uint64_t, DeviceIdentity> identities;
  std::lock_guard lock(mutex);
  auto [known, added] = identities.try_emplace(device.registryID());
  if (added) {
    auto &identity = known->second;
    identity.luid = GetAdapterLuid(device);
    std::memset(identity.name, 0, sizeof(identity.name));
    device.name().getCString((char *)identity.name, sizeof(identity.name), WMTUTF16StringEncoding);
    identity.memory = device.recommendedMaxWorkingSetSize();
  }
  return known->second;
}

class MTLDXGIAdapter : public MTLDXGIObject<IMTLDXGIAdapter> {
public:
  MTLDXGIAdapter(WMT::Device device, IDXGIFactory *factory, Config &config)
      : device_(device), factory_(factory), options_(config) {
    auto identity = IdentityOf(device);
    // what Metal recommends the device's working set be, or less where the configuration says
    memory_ = options_.maxDeviceMemory ? std::min(identity.memory, options_.maxDeviceMemory) : identity.memory;

    if (!options_.customDeviceDesc.empty()) {
      str::transcodeString(
          desc_.Description, sizeof(desc_.Description) / sizeof(desc_.Description[0]) - 1,
          options_.customDeviceDesc.c_str(), options_.customDeviceDesc.size());
    } else {
      std::memcpy(desc_.Description, identity.name, sizeof(desc_.Description));
    }

    // applications know the vendors of PC graphics cards and some leave when they meet another (God of War Ragnarök
    // exits at startup unless it is AMD, Intel or NVIDIA: measured 2026-10-04 over eight IDs). the vendor is AMD's
    // unless the configuration names one (dxgi.customVendorId; Apple's own is 106b); the name is the GPU's
    if (options_.customVendorId >= 0) {
      desc_.VendorId = options_.customVendorId;
    } else {
      desc_.VendorId = 0x1002;
      if (g_extension_enabled == VendorExtension::Nvidia) {
        desc_.VendorId = 0x10DE;
      }
    }

    // and a device of the vendor's, which applications look up in their tables
    // of PC GPUs, where a device ID of 0 is in none: NVIDIA's RTX 4080, the GPU
    // the NGX core's instructions name (src/nvngx/signing/README.md), and the
    // other vendors' of its class, AMD's RX 7900 XTX and Intel's Arc A770.
    // Apple's GPUs have no PCI device ID
    if (options_.customDeviceId >= 0) {
      desc_.DeviceId = options_.customDeviceId;
    } else {
      desc_.DeviceId = desc_.VendorId == 0x10DE   ? 0x2704
                       : desc_.VendorId == 0x1002 ? 0x744C
                       : desc_.VendorId == 0x8086 ? 0x56A0
                                                  : 0;
    }

    desc_.SubSysId =
        options_.customSubSysId >= 0 ? UINT(options_.customSubSysId) : 0;
    desc_.Revision = options_.customRevision >= 0 ? options_.customRevision : 0;
    // as much of it as a SIZE_T holds, which in a 32-bit process is less than there is
    desc_.DedicatedVideoMemory = std::min<uint64_t>(memory_, std::numeric_limits<SIZE_T>::max());
    desc_.DedicatedSystemMemory = 0;
    // the memory is unified (D3D12_FEATURE_DATA_ARCHITECTURE1::UMA), and applications size an integrated GPU's by its
    // shared system memory, as Windows drivers of integrated GPUs report most of theirs: Unity's D3D12 device filter
    // saw 0 MB and fell back to D3D11 (PEAK, 2026-10-24)
    desc_.SharedSystemMemory = desc_.DedicatedVideoMemory;
    desc_.AdapterLuid = identity.luid;
    desc_.Flags = DXGI_ADAPTER_FLAG3_NONE;
    desc_.GraphicsPreemptionGranularity = DXGI_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
    desc_.ComputePreemptionGranularity = DXGI_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
  };

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIAdapter) || riid == __uuidof(IDXGIAdapter1) ||
        riid == __uuidof(IDXGIAdapter2) || riid == __uuidof(IDXGIAdapter3) ||
        riid == __uuidof(IDXGIAdapter4) || riid == __uuidof(IMTLDXGIAdapter)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == kWineDXGIAdapterUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(IDXGIAdapter), riid)) {
      WARN("DXGIAdapter: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) final {
    return factory_->QueryInterface(riid, ppParent);
  }
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC *pDesc) final {
    if (pDesc == nullptr)
      return FAIL(E_INVALIDARG);

    DXGI_ADAPTER_DESC3 desc;
    HRESULT hr = GetDesc3(&desc);

    if (SUCCEEDED(hr)) {
      std::memcpy(pDesc->Description, desc.Description, sizeof(pDesc->Description));
      pDesc->VendorId = desc.VendorId;
      pDesc->DeviceId = desc.DeviceId;
      pDesc->SubSysId = desc.SubSysId;
      pDesc->Revision = desc.Revision;
      pDesc->DedicatedVideoMemory = desc.DedicatedVideoMemory;
      pDesc->DedicatedSystemMemory = desc.DedicatedSystemMemory;
      pDesc->SharedSystemMemory = desc.SharedSystemMemory;
      pDesc->AdapterLuid = desc.AdapterLuid;
    }

    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1 *pDesc) final {
    if (pDesc == nullptr)
      return FAIL(E_INVALIDARG);

    DXGI_ADAPTER_DESC3 desc;
    HRESULT hr = GetDesc3(&desc);

    if (SUCCEEDED(hr)) {
      std::memcpy(pDesc->Description, desc.Description, sizeof(pDesc->Description));
      pDesc->VendorId = desc.VendorId;
      pDesc->DeviceId = desc.DeviceId;
      pDesc->SubSysId = desc.SubSysId;
      pDesc->Revision = desc.Revision;
      pDesc->DedicatedVideoMemory = desc.DedicatedVideoMemory;
      pDesc->DedicatedSystemMemory = desc.DedicatedSystemMemory;
      pDesc->SharedSystemMemory = desc.SharedSystemMemory;
      pDesc->AdapterLuid = desc.AdapterLuid;
      pDesc->Flags = desc.Flags & 0b11;
    }

    return hr;
  }

  HRESULT STDMETHODCALLTYPE GetDesc2(DXGI_ADAPTER_DESC2 *pDesc) final {
    if (pDesc == nullptr)
      return FAIL(E_INVALIDARG);

    DXGI_ADAPTER_DESC3 desc;
    HRESULT hr = GetDesc3(&desc);

    if (SUCCEEDED(hr)) {
      std::memcpy(pDesc->Description, desc.Description, sizeof(pDesc->Description));
      pDesc->VendorId = desc.VendorId;
      pDesc->DeviceId = desc.DeviceId;
      pDesc->SubSysId = desc.SubSysId;
      pDesc->Revision = desc.Revision;
      pDesc->DedicatedVideoMemory = desc.DedicatedVideoMemory;
      pDesc->DedicatedSystemMemory = desc.DedicatedSystemMemory;
      pDesc->SharedSystemMemory = desc.SharedSystemMemory;
      pDesc->AdapterLuid = desc.AdapterLuid;
      pDesc->Flags = desc.Flags & 0b11;
      pDesc->GraphicsPreemptionGranularity = desc.GraphicsPreemptionGranularity;
      pDesc->ComputePreemptionGranularity = desc.ComputePreemptionGranularity;
    }

    return hr;
  }

  HRESULT STDMETHODCALLTYPE GetDesc3(DXGI_ADAPTER_DESC3 *pDesc) final {
    if (pDesc == nullptr)
      return FAIL(E_INVALIDARG);

    *pDesc = desc_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE EnumOutputs(UINT Output,
                                        IDXGIOutput **ppOutput) final {
    InitReturnPtr(ppOutput);

    if (ppOutput == nullptr)
      return FAIL(E_INVALIDARG);

    HMONITOR monitor = wsi::enumMonitors(Output);
    if (monitor == nullptr)
      return DXGI_ERROR_NOT_FOUND;

    *ppOutput = CreateOutput(this, monitor, options_);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  CheckInterfaceSupport(const GUID &guid, LARGE_INTEGER *umd_version) final {
    HRESULT hr = DXGI_ERROR_UNSUPPORTED;

    if (guid == __uuidof(IDXGIDevice) || guid == __uuidof(ID3D10Device) ||
        guid == __uuidof(ID3D10Device1))
      hr = S_OK;

    // Metal has no Windows driver version; applications parse this one as a WDDM driver's, a.b.c.d of 16 bits each,
    // and gate features on it: all ones reads as driver 65535, which they turn down. a high one of today's major (35),
    // as DXVK gives. NVIDIA's public number is the last five decimal digits of c and d ((c % 10) * 10000 + d,
    // 32.0.15.7628 is 576.28), where all ones would be 155.35: 35.0.19.9999 is 999.99
    if (SUCCEEDED(hr) && umd_version) {
      umd_version->HighPart = 0x00230000u;
      umd_version->LowPart = desc_.VendorId == 0x10DE ? 0x0013270fu : 0xffffffffu;
    }

    if (FAILED(hr)) {
      Logger::err("DXGI: CheckInterfaceSupport: Unsupported interface");
      Logger::err(str::format(guid));
    }

    return hr;
  }

  // there is no hardware content protection, so none is ever torn down: the event stays as it is
  HRESULT STDMETHODCALLTYPE
  RegisterHardwareContentProtectionTeardownStatusEvent(HANDLE event,
                                                       DWORD *cookie) override {
    if (!event || !cookie)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    *cookie = ++event_cookie_;
    return S_OK;
  }

  void STDMETHODCALLTYPE
  UnregisterHardwareContentProtectionTeardownStatus(DWORD cookie) override {}

  HRESULT STDMETHODCALLTYPE QueryVideoMemoryInfo(
      UINT NodeIndex, DXGI_MEMORY_SEGMENT_GROUP MemorySegmentGroup,
      DXGI_QUERY_VIDEO_MEMORY_INFO *pVideoMemoryInfo) override {
    if (NodeIndex > 0 || !pVideoMemoryInfo)
      return FAIL(E_INVALIDARG);

    if (MemorySegmentGroup != DXGI_MEMORY_SEGMENT_GROUP_LOCAL &&
        MemorySegmentGroup != DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL)
      return FAIL(E_INVALIDARG);

    // unified memory is all local (D3D12_MEMORY_POOL, Remarks): the other group has nothing. Windows drivers let
    // half of a group be reserved. the usage is asked of Metal at each call, since it is "current" (DXGI,
    // DXGI_QUERY_VIDEO_MEMORY_INFO): an application reads it right after it allocates
    bool local = MemorySegmentGroup == DXGI_MEMORY_SEGMENT_GROUP_LOCAL;
    // the budget follows macOS's memory (mullion_memory.hpp, Budget): at most 95% of the working set, so a game that
    // fills it leaves macOS its share of unified memory (and macOS 26 its kernel: workaround memory_limit), and less
    // under memory pressure
    // and never more than dxgi.maxDeviceMemory, where it is set
    pVideoMemoryInfo->Budget = local ? std::min(memory::Budget(device_), memory_) : 0;
    if (local) {
      uint64_t allocated = device_.currentAllocatedSize();
      pVideoMemoryInfo->CurrentUsage = allocated - std::min(allocated, pooled_memory.load());
    } else {
      pVideoMemoryInfo->CurrentUsage = 0;
    }
    pVideoMemoryInfo->AvailableForReservation = pVideoMemoryInfo->Budget / 2;
    // MULLION_TRACE_MEMORY=heavy: every query; a game polls it each frame
    if (trace::Heavy(trace::Memory) && local)
      TRACE_IN(Memory, "QueryVideoMemoryInfo: usage ", pVideoMemoryInfo->CurrentUsage >> 20, " MB of a budget of ",
               pVideoMemoryInfo->Budget >> 20, " MB");
    pVideoMemoryInfo->CurrentReservation =
        mem_reserved_[uint32_t(MemorySegmentGroup)];
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetVideoMemoryReservation(
      UINT NodeIndex, DXGI_MEMORY_SEGMENT_GROUP MemorySegmentGroup,
      UINT64 Reservation) override {
    DXGI_QUERY_VIDEO_MEMORY_INFO info;
    if (HRESULT hr = QueryVideoMemoryInfo(NodeIndex, MemorySegmentGroup, &info); FAILED(hr))
      return hr;
    if (Reservation > info.AvailableForReservation)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    mem_reserved_[uint32_t(MemorySegmentGroup)] = Reservation;
    return S_OK;
  }

  // the event is set on registration, as Windows sets it, and again each time the budget changes with macOS's memory
  // (mullion_memory.hpp, Budget)
  HRESULT STDMETHODCALLTYPE RegisterVideoMemoryBudgetChangeNotificationEvent(
      HANDLE event, DWORD *cookie) override {
    if (!event || !cookie)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    *cookie = memory::RegisterBudgetEvent(device_, event);
    return S_OK;
  }

  void STDMETHODCALLTYPE
  UnregisterVideoMemoryBudgetChangeNotification(DWORD cookie) override {
    memory::UnregisterBudgetEvent(cookie);
  }

  WMT::Device STDMETHODCALLTYPE GetMTLDevice() final { return device_; }

private:
  WMT::Reference<WMT::Device> device_;
  Com<IDXGIFactory> factory_;
  DxgiOptions options_;
  // what GetDesc3 answers, and the memory behind it before a SIZE_T narrows it: made once, of DeviceIdentity and the
  // configuration, which is the process's
  DXGI_ADAPTER_DESC3 desc_ = {};
  uint64_t memory_ = 0;
  // every device's pooled memory, of all the process's adapters (IMTLDXGIAdapter::PooledMemory)
  static inline std::atomic<uint64_t> pooled_memory = 0;

public:
  void STDMETHODCALLTYPE
  PooledMemory(int64_t delta) override {
    pooled_memory += uint64_t(delta);
  }

private:
  uint64_t mem_reserved_[2] = {0, 0};
  std::atomic<DWORD> event_cookie_{0};
};

Com<IMTLDXGIAdapter> CreateAdapter(WMT::Device Device,
                                   IDXGIFactory2 *pFactory, Config &config) {
  return Com<IMTLDXGIAdapter>::transfer(
      new MTLDXGIAdapter(Device, pFactory, config));
}

} // namespace mullion