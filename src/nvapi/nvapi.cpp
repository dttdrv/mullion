#include "../d3d11/d3d11_interfaces.hpp"
#include "../dxgi/dxgi_interfaces.h"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include "nvapi_lite_common.h"
#include "util_string.hpp"
#include "util_env.hpp"
#include <algorithm>
#include "winemetal.h"
#include "wsi_monitor.hpp"
#include <bit>
#include <cstddef>
#include <string>
#include <vector>
#include <d3d12.h>
#define __NVAPI_EMPTY_SAL
// with d3d12.h NVAPI declares its D3D12 interfaces too, by MSVC's uuid attribute
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes"
#include "nvapi.h"
#pragma clang diagnostic pop
#include "nvapi_interface.h"
#include "nvShaderExtnEnums.h"
#undef __NVAPI_EMPTY_SAL

namespace mullion {
Logger Logger::s_instance("nvapi.log");

static std::atomic_uint32_t s_initialization_count = 0;

NVAPI_INTERFACE
NvAPI_Initialize() {
  if (FAILED(DXGIGetDebugInterface1(0, MULLION_NVEXT_GUID, nullptr))) {
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;
  }
  s_initialization_count++;
  return NVAPI_OK;
};

NVAPI_INTERFACE
NvAPI_Unload() {
  if (!s_initialization_count)
    return NVAPI_API_NOT_INITIALIZED;
  s_initialization_count--;
  return NVAPI_OK;
};

// the driver reported: the display adapter's in Windows' device list (DriverVersion, which a Wine can be set
// to report; NVIDIA's 617.14 is x.x.16.1714, the last five digits), so NVAPI and the device list agree, else the
// largest those digits hold, 999.99, as dxvk-nvapi reports for a driver that is not NVIDIA's: games ask for a minimum,
// and one below it stops at a dialog (Dying Light: The Beast's is 581.08). The branch is r617_00 or r999_00. Games and
// NVIDIA's libraries check both, and copy the branch as a string, so it ends with its NUL
static NvU32
DriverVersion() {
  static NvU32 version = [] {
    WCHAR text[64];
    DWORD size = sizeof(text);
    unsigned a, b, c, d;
    if (RegGetValueW(
            HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000",
            L"DriverVersion", RRF_RT_REG_SZ, nullptr, text, &size
        ) == ERROR_SUCCESS &&
        swscanf(text, L"%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
      NvU32 nvidia = (c * 10000 + d) % 100000;
      if (nvidia >= 30000)
        return nvidia;
    }
    return NvU32(99999);
  }();
  return version;
}

static void
DriverBranch(NvAPI_ShortString branch) {
  auto text = std::format("r{}_00", DriverVersion() / 100);
  memset(branch, 0, sizeof(NvAPI_ShortString));
  memcpy(branch, text.c_str(), std::min(text.size(), sizeof(NvAPI_ShortString) - 1));
}

NVAPI_INTERFACE
NvAPI_SYS_GetDriverAndBranchVersion(NvU32 *pDriverVersion,
                                    NvAPI_ShortString szBuildBranchString) {
  if (!pDriverVersion || !szBuildBranchString)
    return NVAPI_INVALID_ARGUMENT;

  DriverBranch(szBuildBranchString);
  *pDriverVersion = DriverVersion();

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GetDisplayDriverVersion(NvDisplayHandle hNvDisplay, NV_DISPLAY_DRIVER_VERSION *pVersion) {
  std::string adapter_str = "NVIDIA GeForce RTX";

  if (!pVersion)
    return NVAPI_INVALID_ARGUMENT;

  if (pVersion->version != NV_DISPLAY_DRIVER_VERSION_VER)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  pVersion->drvVersion = DriverVersion();
  pVersion->bldChangeListNum = 0;
  DriverBranch(pVersion->szBuildBranchString);
  memset(pVersion->szAdapterString, 0, sizeof(pVersion->szAdapterString));
  memcpy(pVersion->szAdapterString, adapter_str.c_str(), adapter_str.size());

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GetInterfaceVersionString(NvAPI_ShortString szDesc) {
  std::string version_str = "NVAPI Open Source Interface (Mullion-NVAPI)";

  if (!szDesc)
    return NVAPI_INVALID_ARGUMENT;

  memcpy(szDesc, version_str.c_str(), version_str.size());

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_GetCurrentSLIState(IUnknown *pDevice,
                             NV_GET_CURRENT_SLI_STATE *pSliState) {
  if (!pDevice || !pSliState)
    return NVAPI_INVALID_ARGUMENT;

  if (pSliState->version != NV_GET_CURRENT_SLI_STATE_VER1 && pSliState->version != NV_GET_CURRENT_SLI_STATE_VER2)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  pSliState->maxNumAFRGroups = 1;
  pSliState->numAFRGroups = 1;
  pSliState->currentAFRIndex = 0;
  pSliState->nextFrameAFRIndex = 0;
  pSliState->previousFrameAFRIndex = 0;
  pSliState->bIsCurAFRGroupNew = FALSE;
  // version 1 ends before this field
  if (pSliState->version == NV_GET_CURRENT_SLI_STATE_VER2)
    pSliState->numVRSLIGpus = 0;
  return NVAPI_OK;
}

NVAPI_INTERFACE NvAPI_GetErrorMessage(NvAPI_Status nr,
                                      NvAPI_ShortString szDesc) {
  szDesc[0] = '\0';
  return NVAPI_OK;
}

Com<IMTLD3D11ContextExt> GetD3D11ContextExt(IUnknown *pDeviceOrContext) {
  Com<IMTLD3D11ContextExt> context_ext;
  if (FAILED(pDeviceOrContext->QueryInterface(IID_PPV_ARGS(&context_ext)))) {
    Com<ID3D11Device> device;
    if (FAILED(pDeviceOrContext->QueryInterface(IID_PPV_ARGS(&device)))) {
      return nullptr;
    }
    Com<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context_ext)))) {
      return nullptr;
    }
  }
  return context_ext;
}

NVAPI_INTERFACE NvAPI_D3D11_BeginUAVOverlap(__in IUnknown *pDeviceOrContext) {
  if (!pDeviceOrContext)
    return NVAPI_INVALID_ARGUMENT;
  auto context = GetD3D11ContextExt(pDeviceOrContext);
  if (!context)
    return NVAPI_INVALID_ARGUMENT;
  context->BeginUAVOverlap();
  return NVAPI_OK;
}

NVAPI_INTERFACE NvAPI_D3D11_EndUAVOverlap(__in IUnknown *pDeviceOrContext) {
  if (!pDeviceOrContext)
    return NVAPI_INVALID_ARGUMENT;
  auto context = GetD3D11ContextExt(pDeviceOrContext);
  if (!context)
    return NVAPI_INVALID_ARGUMENT;
  context->EndUAVOverlap();
  return NVAPI_OK;
}

NVAPI_INTERFACE NvAPI_D3D11_SetDepthBoundsTest(IUnknown *pDeviceOrContext,
                                               NvU32 bEnable, float fMinDepth,
                                               float fMaxDepth) {
  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE NvAPI_D3D11_IsNvShaderExtnOpCodeSupported(
    __in IUnknown *pDev, __in NvU32 opCode, __out bool *pSupported) {
  switch (opCode) {
  /*
   * UnrealEngine queries it for checking if Nanite capability
   */
  case NV_EXTN_OP_UINT64_ATOMIC:
  /*
   * UnrealEngine queries it for checking if GPU support time query (NVIDIA-specific workaround)
   */
  case NV_EXTN_OP_SHFL:
  /*
   * SOTTR and ROTTR queries it.
   */
  case NV_EXTN_OP_FP16_ATOMIC:
    *pSupported = false;
    break;
  default:
    WARN("nvapi: unsupported shader extension opcode ", opCode);
    *pSupported = false;
    break;
  }
  return NVAPI_OK;
}

// no NVIDIA shader extension is lowered
NVAPI_INTERFACE
NvAPI_D3D12_IsNvShaderExtnOpCodeSupported(ID3D12Device *pDevice, NvU32 opCode, bool *pSupported) {
  if (!pDevice || !pSupported)
    return NVAPI_INVALID_ARGUMENT;
  *pSupported = false;
  return NVAPI_OK;
}

Com<IMTLD3D11DeviceExt> GetD3D11DeviceExt(IUnknown *pDevice) {
  Com<IMTLD3D11DeviceExt> device_ext;
  if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&device_ext)))) {
    return nullptr;
  }
  return device_ext;
}

NVAPI_INTERFACE NvAPI_D3D11_SetNvShaderExtnSlot(__in IUnknown *pDev,
                                                __in NvU32 uavSlot) {
  auto device_ext = GetD3D11DeviceExt(pDev);
  if (!device_ext)
    return NVAPI_INVALID_ARGUMENT;
  device_ext->SetShaderExtensionSlot(uavSlot);
  return NVAPI_OK;
}

// "loop over that draw count and perform the DrawInstancedIndirect operation each time" (nvapi.h). a deferred context
// needs no registered device here
template <bool Indexed>
static NvAPI_Status
MultiDrawIndirect(ID3D11DeviceContext *context, NvU32 count, ID3D11Buffer *args, NvU32 offset, NvU32 stride) {
  constexpr NvU32 min_stride =
      Indexed ? sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS) : sizeof(D3D11_DRAW_INSTANCED_INDIRECT_ARGS);
  if (!context || !args || stride < min_stride)
    return NVAPI_INVALID_ARGUMENT;
  for (NvU32 i = 0; i < count; i++) {
    if constexpr (Indexed)
      context->DrawIndexedInstancedIndirect(args, offset + i * stride);
    else
      context->DrawInstancedIndirect(args, offset + i * stride);
  }
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D11_MultiDrawInstancedIndirect(
    ID3D11DeviceContext *pDevContext11, NvU32 drawCount, ID3D11Buffer *pBuffer, NvU32 alignedByteOffsetForArgs,
    NvU32 alignedByteStrideForArgs
) {
  return MultiDrawIndirect<false>(
      pDevContext11, drawCount, pBuffer, alignedByteOffsetForArgs, alignedByteStrideForArgs
  );
}

NVAPI_INTERFACE
NvAPI_D3D11_MultiDrawIndexedInstancedIndirect(
    ID3D11DeviceContext *pDevContext11, NvU32 drawCount, ID3D11Buffer *pBuffer, NvU32 alignedByteOffsetForArgs,
    NvU32 alignedByteStrideForArgs
) {
  return MultiDrawIndirect<true>(pDevContext11, drawCount, pBuffer, alignedByteOffsetForArgs, alignedByteStrideForArgs);
}

// D3D11CreateDeviceAndSwapChain, and the created device's feature level as NVAPI names it. d3d11.dll is loaded only
// here, as D3D12 programs use NVAPI too, and stays loaded for the device
NVAPI_INTERFACE
NvAPI_D3D11_CreateDeviceAndSwapChain(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc, IDXGISwapChain **ppSwapChain, ID3D11Device **ppDevice,
    D3D_FEATURE_LEVEL *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext,
    NVAPI_DEVICE_FEATURE_LEVEL *pSupportedLevel
) {
  if (!pSupportedLevel)
    return NVAPI_INVALID_ARGUMENT;
  static const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>(
      GetProcAddress(LoadLibraryW(L"d3d11.dll"), "D3D11CreateDeviceAndSwapChain")
  );
  if (!create)
    return NVAPI_ERROR;
  D3D_FEATURE_LEVEL level = {};
  HRESULT hr = create(
      pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain,
      ppDevice, &level, ppImmediateContext
  );
  if (pFeatureLevel)
    *pFeatureLevel = level;
  if (FAILED(hr))
    return NVAPI_ERROR;
  switch (level) {
  case D3D_FEATURE_LEVEL_9_1:
  case D3D_FEATURE_LEVEL_9_2:
  case D3D_FEATURE_LEVEL_9_3:
    *pSupportedLevel = NVAPI_DEVICE_FEATURE_LEVEL_NULL;
    break;
  case D3D_FEATURE_LEVEL_10_0:
    *pSupportedLevel = NVAPI_DEVICE_FEATURE_LEVEL_10_0;
    break;
  case D3D_FEATURE_LEVEL_10_1:
    *pSupportedLevel = NVAPI_DEVICE_FEATURE_LEVEL_10_1;
    break;
  default:
    *pSupportedLevel = NVAPI_DEVICE_FEATURE_LEVEL_11_0;
    break;
  }
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D11_CreateDevice(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion, ID3D11Device **ppDevice,
    D3D_FEATURE_LEVEL *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext,
    NVAPI_DEVICE_FEATURE_LEVEL *pSupportedLevel
) {
  return mullion::NvAPI_D3D11_CreateDeviceAndSwapChain(
      pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, nullptr, nullptr, ppDevice,
      pFeatureLevel, ppImmediateContext, pSupportedLevel
  );
}

NVAPI_INTERFACE
NvAPI_DISP_GetDisplayIdByDisplayName(const char *displayName, NvU32 *displayId) {
  struct MonitorEnumInfo {
    std::string name;
    HMONITOR handle;
    bool is_primary;
  };

  MonitorEnumInfo info;
  info.name = displayName;
  info.handle = nullptr;
  ::EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM lp) -> BOOL {
        auto data = reinterpret_cast<MonitorEnumInfo *>(lp);

        ::MONITORINFOEXW monitor_info;
        monitor_info.cbSize = sizeof(monitor_info);

        if (!::GetMonitorInfoW(hmon, reinterpret_cast<MONITORINFO *>(&monitor_info)))
          return TRUE;

        if (data->name != str::fromws(monitor_info.szDevice))
          return TRUE;

        data->handle = hmon;
        data->is_primary = monitor_info.dwFlags & MONITORINFOF_PRIMARY;
        return FALSE;
      },
      reinterpret_cast<LPARAM>(&info)
  );

  if (!info.handle)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  *displayId = info.is_primary ? WMTGetPrimaryDisplayId() : WMTGetSecondaryDisplayId();

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_GetObjectHandleForResource(IUnknown *pDevice, IUnknown *pResource, NVDX_ObjectHandle *pHandle) {
  /*
   * SLI related API, return resource pointer as fake handle, since we won't use the handle anyway
   */
  *pHandle = (NVDX_ObjectHandle)pResource;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetResourceHint(
    IUnknown *pDev, NVDX_ObjectHandle obj, NVAPI_D3D_SETRESOURCEHINT_CATEGORY dwHintCategory, NvU32 dwHintName,
    NvU32 *pdwHintValue
) {
  /*
   * SLI related API, just do nothing
   */
  return NVAPI_OK;
}

// the GPUs, each named by its Metal device's registry ID, as a physical and as a logical GPU
template <typename Handle>
NvAPI_Status
EnumGPUs(Handle *handles, NvU32 *count) {
  if (!handles || !count)
    return NVAPI_INVALID_ARGUMENT;
  auto devices = WMT::CopyAllDevices();
  if (devices.count() == 0)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;
  *count = devices.count();
  for (unsigned i = 0; i < devices.count(); i++)
    handles[i] = (Handle)devices.object(i).registryID();
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_EnumPhysicalGPUs(NvPhysicalGpuHandle nvGPUHandle[NVAPI_MAX_PHYSICAL_GPUS], NvU32 *pGpuCount) {
  return EnumGPUs(nvGPUHandle, pGpuCount);
}

// whether a handle names a GPU: a Metal device's registry ID
bool
IsGPU(void *handle) {
  auto devices = WMT::CopyAllDevices();
  for (unsigned i = 0; i < devices.count(); i++)
    if (uint64_t(handle) == devices.object(i).registryID())
      return true;
  return false;
}

// a logical GPU is one physical one here, both named by the Metal device's registry ID
NVAPI_INTERFACE
NvAPI_GetLogicalGPUFromPhysicalGPU(NvPhysicalGpuHandle hPhysicalGPU, NvLogicalGpuHandle *pLogicalGPU) {
  if (!pLogicalGPU)
    return NVAPI_INVALID_ARGUMENT;

  if (!IsGPU(hPhysicalGPU))
    return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
  *pLogicalGPU = (NvLogicalGpuHandle)hPhysicalGPU;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_EnumLogicalGPUs(NvLogicalGpuHandle nvGPUHandle[NVAPI_MAX_LOGICAL_GPUS], NvU32 *pGpuCount) {
  return EnumGPUs(nvGPUHandle, pGpuCount);
}

NVAPI_INTERFACE
NvAPI_GetPhysicalGPUsFromDisplay(NvDisplayHandle hNvDisp, NvPhysicalGpuHandle nvGPUHandle[NVAPI_MAX_PHYSICAL_GPUS], NvU32 *pGpuCount) {
  if (!hNvDisp || !nvGPUHandle || !pGpuCount)
    return NVAPI_INVALID_ARGUMENT;

  HMONITOR monitor = (HMONITOR)hNvDisp;
  if (!monitor)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  auto devices = WMT::CopyAllDevices();
  auto adapter_count = devices.count();
  if (adapter_count == 0)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  unsigned count_devices = 0;
  for (unsigned i = 0; i < adapter_count; i++) {
    // TODO: Currently assuming all GPU instances are connected to specific monitor
    nvGPUHandle[count_devices++] = (NvPhysicalGpuHandle)devices.object(i).registryID();
  }
  *pGpuCount = count_devices;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_Disp_GetHdrCapabilities(NvU32 displayId, NV_HDR_CAPABILITIES *pHdrCapabilities) {
  WMTDisplayDescription desc;
  WMTGetDisplayDescription(displayId, &desc);

  switch (pHdrCapabilities->version) {
  case NV_HDR_CAPABILITIES_VER1: {
    *reinterpret_cast<NV_HDR_CAPABILITIES_V1 *>(pHdrCapabilities) = {};
    pHdrCapabilities->version = NV_HDR_CAPABILITIES_VER1;
    break;
  }
  case NV_HDR_CAPABILITIES_VER2: {
    *reinterpret_cast<NV_HDR_CAPABILITIES_V2 *>(pHdrCapabilities) = {};
    pHdrCapabilities->version = NV_HDR_CAPABILITIES_VER2;
    break;
  }
  case NV_HDR_CAPABILITIES_VER3: {
    *pHdrCapabilities = {};
    pHdrCapabilities->version = NV_HDR_CAPABILITIES_VER3;
    break;
  }
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  auto cap_out = reinterpret_cast<NV_HDR_CAPABILITIES_V1 *>(pHdrCapabilities);

  cap_out->isST2084EotfSupported = desc.maximum_potential_edr_color_component_value > 1.0;

  cap_out->display_data.displayPrimary_x0 = desc.red_primaries[0] * 50000;
  cap_out->display_data.displayPrimary_y0 = desc.red_primaries[1] * 50000;
  cap_out->display_data.displayPrimary_x1 = desc.green_primaries[0] * 50000;
  cap_out->display_data.displayPrimary_y1 = desc.green_primaries[1] * 50000;
  cap_out->display_data.displayPrimary_x2 = desc.blue_primaries[0] * 50000;
  cap_out->display_data.displayPrimary_y2 = desc.blue_primaries[1] * 50000;
  cap_out->display_data.displayWhitePoint_x = desc.white_points[0] * 50000;
  cap_out->display_data.displayWhitePoint_y = desc.white_points[1] * 50000;
  cap_out->display_data.desired_content_max_luminance = desc.maximum_potential_edr_color_component_value * 100;
  cap_out->display_data.desired_content_min_luminance = 1;
  cap_out->display_data.desired_content_max_frame_average_luminance =
      cap_out->display_data.desired_content_max_luminance;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_Disp_HdrColorControl(NvU32 displayId, NV_HDR_COLOR_DATA *pHdrColorData) {
  switch (pHdrColorData->version) {
  case NV_HDR_COLOR_DATA_VER1:
  case NV_HDR_COLOR_DATA_VER2:
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  WMTHDRMetadata metadata;
  WMTColorSpace colorspace = WMTColorSpaceSRGB;

  if (pHdrColorData->cmd == NV_HDR_CMD_GET) {
    if (WMTQueryDisplaySetting(displayId, &colorspace, &metadata)) {
      pHdrColorData->hdrMode = colorspace == WMTColorSpaceHDR_scRGB ? NV_HDR_MODE_UHDA
                               : colorspace == WMTColorSpaceHDR_PQ  ? NV_HDR_MODE_UHDA_PASSTHROUGH
                                                                    : NV_HDR_MODE_OFF;
      pHdrColorData->mastering_display_data.displayPrimary_x0 = metadata.red_primary[0];
      pHdrColorData->mastering_display_data.displayPrimary_y0 = metadata.red_primary[1];
      pHdrColorData->mastering_display_data.displayPrimary_x1 = metadata.green_primary[0];
      pHdrColorData->mastering_display_data.displayPrimary_y1 = metadata.green_primary[1];
      pHdrColorData->mastering_display_data.displayPrimary_x2 = metadata.blue_primary[0];
      pHdrColorData->mastering_display_data.displayPrimary_y2 = metadata.blue_primary[1];
      pHdrColorData->mastering_display_data.displayWhitePoint_x = metadata.white_point[0];
      pHdrColorData->mastering_display_data.displayWhitePoint_y = metadata.white_point[1];
      pHdrColorData->mastering_display_data.max_display_mastering_luminance = metadata.max_mastering_luminance;
      pHdrColorData->mastering_display_data.min_display_mastering_luminance = metadata.min_mastering_luminance;
      pHdrColorData->mastering_display_data.max_content_light_level = metadata.max_content_light_level;
      pHdrColorData->mastering_display_data.max_frame_average_light_level = metadata.max_frame_average_light_level;
    } else {
      WMTDisplayDescription desc;
      WMTGetDisplayDescription(displayId, &desc);
      pHdrColorData->hdrMode = NV_HDR_MODE_OFF;
      pHdrColorData->mastering_display_data.displayPrimary_x0 = desc.red_primaries[0] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_y0 = desc.red_primaries[1] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_x1 = desc.green_primaries[0] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_y1 = desc.green_primaries[1] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_x2 = desc.blue_primaries[0] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_y2 = desc.blue_primaries[1] * 50000;
      pHdrColorData->mastering_display_data.displayWhitePoint_x = desc.white_points[0] * 50000;
      pHdrColorData->mastering_display_data.displayWhitePoint_y = desc.white_points[1] * 50000;
      pHdrColorData->mastering_display_data.max_display_mastering_luminance =
          desc.maximum_potential_edr_color_component_value * 100;
      pHdrColorData->mastering_display_data.min_display_mastering_luminance = 1;
      pHdrColorData->mastering_display_data.max_content_light_level =
          desc.maximum_potential_edr_color_component_value * 100;
      pHdrColorData->mastering_display_data.max_frame_average_light_level =
          desc.maximum_potential_edr_color_component_value * 100;
    }
  } else {
    if (pHdrColorData->hdrMode != NV_HDR_MODE_OFF) {
      metadata.red_primary[0] = pHdrColorData->mastering_display_data.displayPrimary_x0;
      metadata.red_primary[1] = pHdrColorData->mastering_display_data.displayPrimary_y0;
      metadata.green_primary[0] = pHdrColorData->mastering_display_data.displayPrimary_x1;
      metadata.green_primary[1] = pHdrColorData->mastering_display_data.displayPrimary_y1;
      metadata.blue_primary[0] = pHdrColorData->mastering_display_data.displayPrimary_x2;
      metadata.blue_primary[1] = pHdrColorData->mastering_display_data.displayPrimary_y2;
      metadata.white_point[0] = pHdrColorData->mastering_display_data.displayWhitePoint_x;
      metadata.white_point[1] = pHdrColorData->mastering_display_data.displayWhitePoint_y;
      metadata.max_mastering_luminance = pHdrColorData->mastering_display_data.max_display_mastering_luminance;
      metadata.min_mastering_luminance = pHdrColorData->mastering_display_data.min_display_mastering_luminance;
      metadata.max_content_light_level = pHdrColorData->mastering_display_data.max_content_light_level;
      metadata.max_frame_average_light_level = pHdrColorData->mastering_display_data.max_frame_average_light_level;
      colorspace = pHdrColorData->hdrMode == NV_HDR_MODE_UHDA ? WMTColorSpaceHDR_scRGB : WMTColorSpaceHDR_PQ;
      WMTUpdateDisplaySetting(displayId, colorspace, &metadata);
    } else {
      WMTUpdateDisplaySetting(displayId, WMTColorSpaceSRGB, nullptr);
    }
  }

  if (pHdrColorData->version == NV_HDR_COLOR_DATA_VER2) {
    auto pHDRColorDataV2 = reinterpret_cast<NV_HDR_COLOR_DATA_V2 *>(pHdrColorData);
    if (pHDRColorDataV2->cmd == NV_HDR_CMD_GET) {
      pHDRColorDataV2->hdrColorFormat = NV_COLOR_FORMAT_RGB;
      pHDRColorDataV2->hdrDynamicRange = NV_DYNAMIC_RANGE_VESA;
      pHDRColorDataV2->hdrBpc = NV_BPC_10;
    }
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_EnumNvidiaDisplayHandle(NvU32 thisEnum, NvDisplayHandle *pNvDispHandle) {
  if (!pNvDispHandle)
    return NVAPI_INVALID_ARGUMENT;

  HMONITOR monitor = wsi::enumMonitors(thisEnum);

  if (!monitor)
    return NVAPI_END_ENUMERATION;
  *pNvDispHandle = (NvDisplayHandle)monitor;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetConnectedDisplayIds(
    NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_DISPLAYIDS *pDisplayIds, NvU32 *pDisplayIdCount, NvU32 flags
) {
  if (pDisplayIdCount == nullptr)
    return NVAPI_INVALID_ARGUMENT;

  auto primary_display_id = WMTGetPrimaryDisplayId();
  auto nonprimary_display_id = WMTGetSecondaryDisplayId();

  unsigned count = primary_display_id != 0 ? nonprimary_display_id != 0 ? 2 : 1 : 0;
  if (pDisplayIds == nullptr) {
    *pDisplayIdCount = count;
    return NVAPI_OK;
  }

  if (*pDisplayIdCount < count) {
    *pDisplayIdCount = count;
    return NVAPI_INSUFFICIENT_BUFFER;
  }

  for (unsigned i = 0; i < count; i++) {
    auto version = pDisplayIds[i].version;
    switch (version) {
    case NV_GPU_DISPLAYIDS_VER1:
    case NV_GPU_DISPLAYIDS_VER2:
      break;
    default:
      return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    }
    pDisplayIds[i] = {};
    pDisplayIds[i].version = version;
    pDisplayIds[i].displayId = i ? nonprimary_display_id : primary_display_id;
    pDisplayIds[i].connectorType = NV_MONITOR_CONN_TYPE_UNKNOWN;
    pDisplayIds[i].isActive = true;
    pDisplayIds[i].isConnected = true;
    pDisplayIds[i].isPhysicallyConnected = true;
  }
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DISP_GetMonitorCapabilities(__in NvU32 displayId, __inout NV_MONITOR_CAPABILITIES *pMonitorCapabilities) {
  if (!pMonitorCapabilities)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetAllClockFrequencies(__in NvPhysicalGpuHandle hPhysicalGPU,
                                 __inout NV_GPU_CLOCK_FREQUENCIES *pClkFreqs) {
  if (!pClkFreqs)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetArchInfo(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_ARCH_INFO *pGpuArchInfo) {
  if (!hPhysicalGpu || !pGpuArchInfo)
    return NVAPI_INVALID_ARGUMENT;

  // NVIDIA GeForce RTX 4090
  switch (pGpuArchInfo->version) {
    case NV_GPU_ARCH_INFO_VER_1: {
      auto pGpuArchInfoV1 = (NV_GPU_ARCH_INFO_V1 *)(pGpuArchInfo);
      pGpuArchInfoV1->architecture = NV_GPU_ARCHITECTURE_AD100;
      pGpuArchInfoV1->implementation = NV_GPU_ARCH_IMPLEMENTATION_AD102;
      pGpuArchInfoV1->revision = NV_GPU_CHIP_REV_UNKNOWN;
      break;
    }
    case NV_GPU_ARCH_INFO_VER_2:
      pGpuArchInfo->architecture_id = NV_GPU_ARCHITECTURE_AD100;
      pGpuArchInfo->implementation_id = NV_GPU_ARCH_IMPLEMENTATION_AD102;
      pGpuArchInfo->revision_id = NV_GPU_CHIP_REV_UNKNOWN;
      break;
    default:
      return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetGpuCoreCount(NvPhysicalGpuHandle hPhysicalGpu, NvU32 *pCount) {
  if (!hPhysicalGpu || !pCount)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetBusId(NvPhysicalGpuHandle hPhysicalGpu, NvU32 *pBusId) {
  if (!hPhysicalGpu || !pBusId)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetBusType(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_BUS_TYPE *pBusType) {
  if (!hPhysicalGpu || !pBusType)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetMemoryInfo(NvPhysicalGpuHandle hPhysicalGpu, NV_DISPLAY_DRIVER_MEMORY_INFO *pMemoryInfo) {
  if (!hPhysicalGpu || !pMemoryInfo)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetMemoryInfoEx(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_MEMORY_INFO_EX *pMemoryInfo) {
  if (!hPhysicalGpu || !pMemoryInfo)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetFullName(NvPhysicalGpuHandle hPhysicalGpu, NvAPI_ShortString szName) {
  std::string adapter_str = "NVIDIA GeForce RTX 4090";

  if (!szName)
    return NVAPI_INVALID_ARGUMENT;

  memcpy(szName, adapter_str.c_str(), adapter_str.size());

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DISP_GetGDIPrimaryDisplayId(NvU32 *displayId) {
  if (!displayId)
    return NVAPI_INVALID_ARGUMENT;
  *displayId = WMTGetPrimaryDisplayId();
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_GetSleepStatus(IUnknown *pDev, NV_GET_SLEEP_STATUS_PARAMS *pGetSleepStatusParams) {
  if (!pDev || !pGetSleepStatusParams)
    return NVAPI_INVALID_ARGUMENT;

  switch (pGetSleepStatusParams->version) {
  case NV_GET_SLEEP_STATUS_PARAMS_VER1:
    pGetSleepStatusParams->bLowLatencyMode = false;
    pGetSleepStatusParams->bFsVrr = false;
    pGetSleepStatusParams->bCplVsyncOn = false;
    pGetSleepStatusParams->sleepIntervalUs = 0;
    pGetSleepStatusParams->bUseGameSleep = false;
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetSleepMode(IUnknown *pDev, NV_SET_SLEEP_MODE_PARAMS *pSetSleepModeParams) {
  if (!pDev || !pSetSleepModeParams)
    return NVAPI_INVALID_ARGUMENT;

  switch (pSetSleepModeParams->version) {
  case NV_SET_SLEEP_MODE_PARAMS_VER1:
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetLatencyMarker(IUnknown *pDev, NV_LATENCY_MARKER_PARAMS *pSetLatencyMarkerParams) {
  if (!pDev || !pSetLatencyMarkerParams)
    return NVAPI_INVALID_ARGUMENT;

  switch (pSetLatencyMarkerParams->version) {
  case NV_LATENCY_MARKER_PARAMS_VER1:
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

// Reflex Sync, which Streamline's Frame Generation pacing (RSYNC) hands its queue timing to every frame: the timing is
// for the driver's present metering, and Streamline paces the frames itself, as it does on GPUs without metering
NVAPI_INTERFACE
NvAPI_D3D_SetReflexSync(IUnknown *pDev, NV_SET_REFLEX_SYNC_PARAMS *pSetReflexSyncParams) {
  if (!pDev || !pSetReflexSyncParams)
    return NVAPI_INVALID_ARGUMENT;
  if (pSetReflexSyncParams->version != NV_SET_REFLEX_SYNC_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  return NVAPI_OK;
}

// the frame markers of a queue whose work is not the frame's (Frame Generation's), and which queues those are: for
// Reflex's latency reports, which have no figures here (NvAPI_D3D_GetLatency)
NVAPI_INTERFACE
NvAPI_D3D12_SetAsyncFrameMarker(ID3D12CommandQueue *pCommandQueue, NV_ASYNC_FRAME_MARKER_PARAMS *pSetAsyncFrameMarkerParams) {
  if (!pCommandQueue || !pSetAsyncFrameMarkerParams)
    return NVAPI_INVALID_ARGUMENT;
  if (pSetAsyncFrameMarkerParams->version != NV_ASYNC_FRAME_MARKER_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D12_NotifyOutOfBandCommandQueue(ID3D12CommandQueue *pCommandQueue, NV_OUT_OF_BAND_CQ_TYPE cqType) {
  return pCommandQueue ? NVAPI_OK : NVAPI_INVALID_ARGUMENT;
}

NVAPI_INTERFACE
NvAPI_D3D_Sleep(IUnknown *pDev) {
  if (!pDev)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_GetLatency(IUnknown *pDev, NV_LATENCY_RESULT_PARAMS *pGetLatencyParams) {
  if (!pDev || !pGetLatencyParams)
    return NVAPI_INVALID_ARGUMENT;

  switch (pGetLatencyParams->version) {
  case NV_LATENCY_RESULT_PARAMS_VER1:
    memset(pGetLatencyParams->frameReport, 0, sizeof(pGetLatencyParams->frameReport));
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetPstates20(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_PERF_PSTATES20_INFO *pPstatesInfo) {
  if (!hPhysicalGpu || !pPstatesInfo)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NO_IMPLEMENTATION;
}

NVAPI_INTERFACE
NvAPI_Mosaic_GetDisplayViewportsByResolution(NvU32 displayId, NvU32 srcWidth, NvU32 srcHeight, NV_RECT viewports[NV_MOSAIC_MAX_DISPLAYS], NvU8 *bezelCorrected) {
  return NVAPI_MOSAIC_NOT_ACTIVE;
}

NVAPI_INTERFACE
NvAPI_Stereo_IsEnabled(NvU8 *pIsStereoEnabled) {
  if (!pIsStereoEnabled)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_STEREO_NOT_INITIALIZED;
}

NVAPI_INTERFACE
NvAPI_Stereo_SetDriverMode(NV_STEREO_DRIVER_MODE mode) {
  return NVAPI_STEREO_NOT_INITIALIZED;
}

// driver settings (DRS) as a driver that has none for any program: a session with its base and global profile, no
// application profiles, and no setting anywhere, so what asks (Streamline, which needs a session for Frame Generation)
// uses its defaults
static int drs_session, drs_base_profile;

NVAPI_INTERFACE
NvAPI_DRS_CreateSession(NvDRSSessionHandle *phSession) {
  if (!phSession)
    return NVAPI_INVALID_ARGUMENT;
  *phSession = reinterpret_cast<NvDRSSessionHandle>(&drs_session);
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_DestroySession(NvDRSSessionHandle hSession) {
  return hSession == reinterpret_cast<NvDRSSessionHandle>(&drs_session) ? NVAPI_OK : NVAPI_INVALID_HANDLE;
}

NVAPI_INTERFACE
NvAPI_DRS_LoadSettings(NvDRSSessionHandle hSession) {
  return hSession == reinterpret_cast<NvDRSSessionHandle>(&drs_session) ? NVAPI_OK : NVAPI_INVALID_HANDLE;
}

NVAPI_INTERFACE
NvAPI_DRS_GetBaseProfile(NvDRSSessionHandle hSession, NvDRSProfileHandle *phProfile) {
  if (!phProfile)
    return NVAPI_INVALID_ARGUMENT;
  *phProfile = reinterpret_cast<NvDRSProfileHandle>(&drs_base_profile);
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_GetCurrentGlobalProfile(NvDRSSessionHandle hSession, NvDRSProfileHandle *phProfile) {
  if (!phProfile)
    return NVAPI_INVALID_ARGUMENT;
  *phProfile = reinterpret_cast<NvDRSProfileHandle>(&drs_base_profile);
  return NVAPI_OK;
}

// the base profile, which is the global one too, is the only one
NVAPI_INTERFACE
NvAPI_DRS_GetNumProfiles(NvDRSSessionHandle hSession, NvU32 *numProfiles) {
  if (!numProfiles)
    return NVAPI_INVALID_ARGUMENT;
  *numProfiles = 1;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_EnumProfiles(NvDRSSessionHandle hSession, NvU32 index, NvDRSProfileHandle *phProfile) {
  return index ? NVAPI_END_ENUMERATION : mullion::NvAPI_DRS_GetBaseProfile(hSession, phProfile);
}

// without a name, as NvAPI_DRS_FindProfileByName finds none
NVAPI_INTERFACE
NvAPI_DRS_GetProfileInfo(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NVDRS_PROFILE *pProfileInfo) {
  if (!pProfileInfo)
    return NVAPI_INVALID_ARGUMENT;
  if (pProfileInfo->version != NVDRS_PROFILE_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  if (hProfile != reinterpret_cast<NvDRSProfileHandle>(&drs_base_profile))
    return NVAPI_INVALID_HANDLE;
  *pProfileInfo = {};
  pProfileInfo->version = NVDRS_PROFILE_VER1;
  pProfileInfo->gpuSupport.geforce = 1;
  pProfileInfo->isPredefined = 1;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_FindProfileByName(NvDRSSessionHandle hSession, NvAPI_UnicodeString profileName, NvDRSProfileHandle *phProfile) {
  return NVAPI_PROFILE_NOT_FOUND;
}

NVAPI_INTERFACE
NvAPI_DRS_FindApplicationByName(
    NvDRSSessionHandle hSession, NvAPI_UnicodeString appName, NvDRSProfileHandle *phProfile,
    NVDRS_APPLICATION *pApplication
) {
  return NVAPI_EXECUTABLE_NOT_FOUND;
}

NVAPI_INTERFACE
NvAPI_DRS_GetSetting(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NvU32 settingId, NVDRS_SETTING *pSetting) {
  return pSetting ? NVAPI_SETTING_NOT_FOUND : NVAPI_INVALID_ARGUMENT;
}

// the adapter's LUID as DXGI reports it (dxgi_adapter.cpp): Wine's for the primary display where there is one Metal
// device, else one made from the Metal registry ID. Streamline and games match NVIDIA's GPUs to DXGI adapters by it
// (NvAPI_GPU_GetLogicalGpuInfo, NvAPI_GPU_GetAdapterIdFromPhysicalGpu), so DLSS is unsupported where they differ
LUID
GetAdapterLuid(uint64_t registry_id) {
  if (WMT::CopyAllDevices().count() == 1) {
    auto gdi = GetModuleHandleA("gdi32.dll");
    auto open_adapter = gdi ? reinterpret_cast<NTSTATUS(WINAPI *)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *)>(
                                  GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName"))
                            : nullptr;
    auto close_adapter = gdi ? reinterpret_cast<NTSTATUS(WINAPI *)(const D3DKMT_CLOSEADAPTER *)>(
                                   GetProcAddress(gdi, "D3DKMTCloseAdapter"))
                             : nullptr;
    D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open = {};
    if (open_adapter && wsi::getDisplayName(wsi::getDefaultMonitor(), open.DeviceName) && !open_adapter(&open)) {
      D3DKMT_CLOSEADAPTER close = {};
      close.hAdapter = open.hAdapter;
      if (close_adapter)
        close_adapter(&close);
      return open.AdapterLuid;
    }
  }
  return std::bit_cast<LUID>(__builtin_bswap64(registry_id));
}

NVAPI_INTERFACE
NvAPI_GPU_GetAdapterIdFromPhysicalGpu(NvPhysicalGpuHandle hPhysicalGpu, void *pOSAdapterId) {
  if (!pOSAdapterId)
    return NVAPI_INVALID_ARGUMENT;

  if (!IsGPU(hPhysicalGpu))
    return NVAPI_INVALID_ARGUMENT;
  *reinterpret_cast<LUID *>(pOSAdapterId) = GetAdapterLuid(uint64_t(hPhysicalGpu));
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetLogicalGpuInfo(NvLogicalGpuHandle hLogicalGpu, NV_LOGICAL_GPU_DATA *pLogicalGpuData) {
  if (!pLogicalGpuData)
    return NVAPI_INVALID_ARGUMENT;

  if (!IsGPU(hLogicalGpu))
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  switch (pLogicalGpuData->version) {
  case NV_LOGICAL_GPU_DATA_VER1:
    pLogicalGpuData->physicalGpuCount = 1;
    memset(pLogicalGpuData->physicalGpuHandles, 0, sizeof(pLogicalGpuData->physicalGpuHandles));
    pLogicalGpuData->physicalGpuHandles[0] = (NvPhysicalGpuHandle)hLogicalGpu;
    *reinterpret_cast<LUID *>(pLogicalGpuData->pOSAdapterId) = GetAdapterLuid(uint64_t(hLogicalGpu));
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

// none of NVIDIA's ray tracing extensions is Metal's: thread reordering is a no-op ("Thread reordering acts as a
// no-op"), as no NVIDIA shader extension is lowered, and opacity and displacement micromaps, cluster operations,
// partitioned top-level structures, spheres and linear swept spheres are not there. each caps type is the value of
// its enum, and "dataSize ... Must match the size of the caps data requested" (nvapi.h, NvAPI_D3D12_GetRaytracingCaps)
NVAPI_INTERFACE
NvAPI_D3D12_GetRaytracingCaps(
    ID3D12Device *pDevice, NVAPI_D3D12_RAYTRACING_CAPS_TYPE type, void *pData, size_t dataSize
) {
  if (!pDevice || !pData)
    return NVAPI_INVALID_POINTER;

  NvU32 none;
  switch (type) {
  case NVAPI_D3D12_RAYTRACING_CAPS_TYPE_THREAD_REORDERING:
    none = NVAPI_D3D12_RAYTRACING_THREAD_REORDERING_CAP_NONE;
    break;
  case NVAPI_D3D12_RAYTRACING_CAPS_TYPE_OPACITY_MICROMAP:
    none = NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_CAP_NONE;
    break;
  case NVAPI_D3D12_RAYTRACING_CAPS_TYPE_DISPLACEMENT_MICROMAP:
    none = NVAPI_D3D12_RAYTRACING_DISPLACEMENT_MICROMAP_CAP_NONE;
    break;
  case NVAPI_D3D12_RAYTRACING_CAPS_TYPE_CLUSTER_OPERATIONS:
    none = NVAPI_D3D12_RAYTRACING_CLUSTER_OPERATIONS_CAP_NONE;
    break;
  case NVAPI_D3D12_RAYTRACING_CAPS_TYPE_PARTITIONED_TLAS:
    none = NVAPI_D3D12_RAYTRACING_PARTITIONED_TLAS_CAP_NONE;
    break;
  case NVAPI_D3D12_RAYTRACING_CAPS_TYPE_SPHERES:
    none = NVAPI_D3D12_RAYTRACING_SPHERES_CAP_NONE;
    break;
  case NVAPI_D3D12_RAYTRACING_CAPS_TYPE_LINEAR_SWEPT_SPHERES:
    none = NVAPI_D3D12_RAYTRACING_LINEAR_SWEPT_SPHERES_CAP_NONE;
    break;
  default:
    return NVAPI_INVALID_ARGUMENT;
  }
  // every caps type is an enum of flags
  if (dataSize != sizeof(NVAPI_D3D12_RAYTRACING_THREAD_REORDERING_CAPS))
    return NVAPI_INVALID_ARGUMENT;
  memcpy(pData, &none, sizeof(none));
  return NVAPI_OK;
}

// an extended build's inputs as Direct3D's, where they are only what Direct3D has: triangles and boxes, and the build
// flags Direct3D defines, which NVAPI's take the values of
// (NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS_EX). micromaps, spheres, linear swept spheres and the
// flags of micromaps and of data access are refused, as their caps say none of them is there. a top-level structure's
// instances keep their flags, of which Metal's take the four Direct3D has: the two of micromaps change nothing without
// them
static NvAPI_Status
StandardInputs(
    const NVAPI_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_EX &in,
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &out, std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> &geometries
) {
  constexpr NvU32 standard_flags = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE_EX |
                                   NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION_EX |
                                   NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE_EX |
                                   NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD_EX |
                                   NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY_EX |
                                   NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE_EX;
  if (in.flags & ~standard_flags)
    return NVAPI_NOT_SUPPORTED;
  out = {in.type, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS(in.flags), in.numDescs, in.descsLayout};
  if (in.type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
    out.InstanceDescs = in.instanceDescs;
    return NVAPI_OK;
  }
  if (in.type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL ||
      (in.descsLayout != D3D12_ELEMENTS_LAYOUT_ARRAY && in.descsLayout != D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS))
    return NVAPI_INVALID_ARGUMENT;
  // the stride covers the members a triangle or box geometry has, which is all that is read of each
  bool array = in.descsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY;
  if (in.numDescs && (array ? !in.pGeometryDescs : !in.ppGeometryDescs))
    return NVAPI_INVALID_ARGUMENT;
  if (in.numDescs && array &&
      in.geometryDescStrideInBytes < offsetof(NVAPI_D3D12_RAYTRACING_GEOMETRY_DESC_EX, triangles) +
                                         sizeof(D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC))
    return NVAPI_INVALID_ARGUMENT;
  geometries.resize(in.numDescs);
  for (NvU32 i = 0; i < in.numDescs; i++) {
    auto &desc = array
                     ? *reinterpret_cast<const NVAPI_D3D12_RAYTRACING_GEOMETRY_DESC_EX *>(
                           reinterpret_cast<const char *>(in.pGeometryDescs) + size_t(i) * in.geometryDescStrideInBytes
                       )
                     : *in.ppGeometryDescs[i];
    auto &geometry = geometries[i] = {};
    geometry.Flags = desc.flags;
    switch (desc.type) {
    case NVAPI_D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES_EX:
      geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
      geometry.Triangles = desc.triangles;
      break;
    case NVAPI_D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS_EX:
      geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
      geometry.AABBs = desc.aabbs;
      break;
    default:
      return NVAPI_NOT_SUPPORTED;
    }
  }
  out.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  out.pGeometryDescs = geometries.data();
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D12_GetRaytracingAccelerationStructurePrebuildInfoEx(
    ID3D12Device5 *pDevice, NVAPI_GET_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_EX_PARAMS *pParams
) {
  if (!pDevice || !pParams)
    return NVAPI_INVALID_ARGUMENT;
  if (pParams->version != NVAPI_GET_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_EX_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  if (!pParams->pDesc || !pParams->pInfo)
    return NVAPI_INVALID_ARGUMENT;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs;
  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
  if (auto status = StandardInputs(*pParams->pDesc, inputs, geometries); status != NVAPI_OK)
    return status;
  pDevice->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, pParams->pInfo);
  return NVAPI_OK;
}

// "an extension of ID3D12GraphicsCommandList4::BuildRaytracingAccelerationStructure()": the same build, of the
// standard inputs, with its post-build information
NVAPI_INTERFACE
NvAPI_D3D12_BuildRaytracingAccelerationStructureEx(
    ID3D12GraphicsCommandList4 *pCommandList, const NVAPI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_EX_PARAMS *pParams
) {
  if (!pCommandList || !pParams)
    return NVAPI_INVALID_ARGUMENT;
  if (pParams->version != NVAPI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_EX_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  if (!pParams->pDesc)
    return NVAPI_INVALID_ARGUMENT;
  if (pParams->numPostbuildInfoDescs && !pParams->pPostbuildInfoDescs)
    return NVAPI_INVALID_COMBINATION;
  auto &ex = *pParams->pDesc;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{
      ex.destAccelerationStructureData, {}, ex.sourceAccelerationStructureData, ex.scratchAccelerationStructureData
  };
  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
  if (auto status = StandardInputs(ex.inputs, desc.Inputs, geometries); status != NVAPI_OK)
    return status;
  pCommandList->BuildRaytracingAccelerationStructure(
      &desc, pParams->numPostbuildInfoDescs, pParams->pPostbuildInfoDescs
  );
  return NVAPI_OK;
}

static void *QueryInterfaceImpl(NvU32 id);

// MULLION_LOG_LEVEL=debug lists every function a program asks for, and whether it got one
extern "C" __cdecl void *nvapi_QueryInterface(NvU32 id) {
  void *function = QueryInterfaceImpl(id);
  if (Logger::logLevel() <= LogLevel::Debug)
    Logger::debug(str::format("nvapi: QueryInterface ", std::hex, id, function ? "" : " (none)"));
  return function;
}

static void *QueryInterfaceImpl(NvU32 id) {
  switch (id) {
  case 0x0150e828:
    return (void *)&NvAPI_Initialize;
  case 0x33c7358c:
  case 0x593e8644:
  case 0xad298d3f:
  case 0xd7c61344:
  case 0xd44d3c4e:
  case 0x6d67533c:
  case 0xb7fbdbfa:
  case 0xc99f4a67:
    // unknown functions
    return nullptr;
  case 0x2926aaad:
    return (void *)&NvAPI_SYS_GetDriverAndBranchVersion;
  case 0xf951a4d1:
    return (void *)&NvAPI_GetDisplayDriverVersion;
  case 0x01053fa5:
    return (void *)&NvAPI_GetInterfaceVersionString;
  case 0x4b708b54:
    return (void *)&NvAPI_D3D_GetCurrentSLIState;
  case 0xd22bdd7e:
    return (void *)&NvAPI_Unload;
  case 0x6c2d048c:
    return (void *)&NvAPI_GetErrorMessage;
  case 0x65b93ca8:
    return (void *)&NvAPI_D3D11_BeginUAVOverlap;
  case 0x2216a357:
    return (void *)&NvAPI_D3D11_EndUAVOverlap;
  case 0x7aaf7a04:
    return (void *)&NvAPI_D3D11_SetDepthBoundsTest;
  case 0x5f68da40:
    return (void *)&NvAPI_D3D11_IsNvShaderExtnOpCodeSupported;
  case 0x8e90bb9f:
    return (void *)&NvAPI_D3D11_SetNvShaderExtnSlot;
  case 0x3dfacec8:
    return (void *)&NvAPI_D3D12_IsNvShaderExtnOpCodeSupported;
  case 0xd4e26bbf:
    return (void *)&NvAPI_D3D11_MultiDrawInstancedIndirect;
  case 0x59e890f9:
    return (void *)&NvAPI_D3D11_MultiDrawIndexedInstancedIndirect;
  case 0x6a16d3a0:
    return (void *)&NvAPI_D3D11_CreateDevice;
  case 0xbb939ee5:
    return (void *)&NvAPI_D3D11_CreateDeviceAndSwapChain;
  case 0xae457190:
    return (void *)&NvAPI_DISP_GetDisplayIdByDisplayName;
  case 0xfceac864:
    return (void *)&NvAPI_D3D_GetObjectHandleForResource;
  case 0x6c0ed98c:
    return (void *)&NvAPI_D3D_SetResourceHint;
  case 0xe5ac921f:
    return (void *)&NvAPI_EnumPhysicalGPUs;
  case 0x48b3ea59:
    return (void *)&NvAPI_EnumLogicalGPUs;
  case 0xadd604d1:
    return (void *)&NvAPI_GetLogicalGPUFromPhysicalGPU;
  case 0x34ef9506:
    return (void *)&NvAPI_GetPhysicalGPUsFromDisplay;
  case 0x351da224:
    return (void *)&NvAPI_Disp_HdrColorControl;
  case 0x84f2a8df:
    return (void *)&NvAPI_Disp_GetHdrCapabilities;
  case 0x3b05c7e1:
    return (void *)&NvAPI_DISP_GetMonitorCapabilities;
  case 0x9abdd40d:
    return (void *)&NvAPI_EnumNvidiaDisplayHandle;
  case 0x0078dba2:
    return (void *)&NvAPI_GPU_GetConnectedDisplayIds;
  case 0x1e9d8a31:
    return (void *)&NvAPI_DISP_GetGDIPrimaryDisplayId;
  case 0xd8265d24:
    return (void *)&NvAPI_GPU_GetArchInfo;
  case 0xdcb616c3:
    return (void *)&NvAPI_GPU_GetAllClockFrequencies;
  case 0xc7026a87:
    return (void *)&NvAPI_GPU_GetGpuCoreCount;
  case 0x1be0b8e5:
    return (void *)&NvAPI_GPU_GetBusId;
  case 0x1bb18724:
    return (void *)&NvAPI_GPU_GetBusType;
  case 0x07f9b368:
    return (void *)&NvAPI_GPU_GetMemoryInfo;
  case 0xc0599498:
    return (void *)&NvAPI_GPU_GetMemoryInfoEx;
  case 0xceee8e9f:
    return (void *)&NvAPI_GPU_GetFullName;
  case 0x6ff81213:
    return (void *)&NvAPI_GPU_GetPstates20;
  case 0xaef96ca1:
    return (void *)&NvAPI_D3D_GetSleepStatus;
  case 0xac1ca9e0:
    return (void *)&NvAPI_D3D_SetSleepMode;
  case 0xd9984c05:
    return (void *)&NvAPI_D3D_SetLatencyMarker;
  case 0x852cd1d2:
    return (void *)&NvAPI_D3D_Sleep;
  case 0xb9f6faff:
    return (void *)&NvAPI_D3D_SetReflexSync;
  case 0x13c98f73:
    return (void *)&NvAPI_D3D12_SetAsyncFrameMarker;
  case 0x03d6e8cb:
    return (void *)&NvAPI_D3D12_NotifyOutOfBandCommandQueue;
  case 0x1a587f9c:
    return (void *)&NvAPI_D3D_GetLatency;
  case 0xdc6dc8d3:
    return (void *)&NvAPI_Mosaic_GetDisplayViewportsByResolution;
  case 0x348ff8e1:
    return (void *)&NvAPI_Stereo_IsEnabled;
  case 0x5e8f0bec:
    return (void *)&NvAPI_Stereo_SetDriverMode;
  case 0x0694d52e:
    return (void *)&NvAPI_DRS_CreateSession;
  case 0x375dbd6b:
    return (void *)&NvAPI_DRS_LoadSettings;
  case 0xdad9cff8:
    return (void *)&NvAPI_DRS_DestroySession;
  case 0xda8466a0:
    return (void *)&NvAPI_DRS_GetBaseProfile;
  case 0x617bff9f:
    return (void *)&NvAPI_DRS_GetCurrentGlobalProfile;
  case 0x1dae4fbc:
    return (void *)&NvAPI_DRS_GetNumProfiles;
  case 0xbc371ee0:
    return (void *)&NvAPI_DRS_EnumProfiles;
  case 0x61cd6fd6:
    return (void *)&NvAPI_DRS_GetProfileInfo;
  case 0x7e4a9a0b:
    return (void *)&NvAPI_DRS_FindProfileByName;
  case 0xeee566b2:
    return (void *)&NvAPI_DRS_FindApplicationByName;
  case 0x73bf8338:
    return (void *)&NvAPI_DRS_GetSetting;
  case 0x0ff07fde:
    return (void *)&NvAPI_GPU_GetAdapterIdFromPhysicalGpu;
  case 0x842b066e:
    return (void *)&NvAPI_GPU_GetLogicalGpuInfo;
  case 0x85a6c2a0:
    return (void *)&NvAPI_D3D12_GetRaytracingCaps;
  case 0x8d025b77:
    return (void *)&NvAPI_D3D12_GetRaytracingAccelerationStructurePrebuildInfoEx;
  case 0xe24ead45:
    return (void *)&NvAPI_D3D12_BuildRaytracingAccelerationStructureEx;
  default:
    break;
  }

  for (auto &iface : nvapi_interface_table) {
    if (iface.id == id) {
      ERR("nvapi: function ", iface.func, " not implemented");
      return nullptr;
    }
  }
  ERR("nvapi: function id ", id, " not implemented");
  return nullptr;
}

}; // namespace mullion

// NVAPI answers only programs Mullion shows an NVIDIA GPU to: those DXGI turns NVEXT on for (NvidiaExtensionRequested
// in dxgi.cpp: MULLION_ENABLE_NVEXT=1, or dxgi.customVendorId = 10de unless MULLION_ENABLE_NVEXT=0). Avoid calling
// Config::getInstance() under the PE loader lock; NvAPI_Initialize() checks DXGI's NVEXT state for config gating.
extern "C" BOOL WINAPI
DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;
  if (mullion::env::getEnvVar("MULLION_ENABLE_NVEXT") == "0")
    return FALSE;
  DisableThreadLibraryCalls(instance);
  return TRUE;
}
