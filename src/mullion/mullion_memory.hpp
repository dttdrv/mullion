#pragma once
#include "Metal.hpp"
#include "mullion_workarounds.hpp"
#include <cstdint>

namespace mullion::memory {

// the memory an application is told it may use and the most Mullion lets it allocate: 95% of the device's
// recommendedMaxWorkingSetSize, leaving the system its share of unified memory (and macOS 26 its kernel: Admit)
uint64_t Limit(WMT::Device device);

// whether the macOS release faults on going past recommendedMaxWorkingSetSize (macOS 26 and earlier)
bool OverLimitPanics();

// the budget an application is told (DXGI's QueryVideoMemoryInfo): Limit while macOS has memory to spare, and less as
// it runs short, as Windows lowers a budget under memory pressure so a game shrinks its pools before the system pages
// (BudgetAt, mullion_budget.hpp). Asked of macOS at most every 250 ms, since a game polls it each frame
// (MULLION_MEMORY_BUDGET=fixed keeps it at Limit). The budget at normal pressure is 0.7 of
// recommendedMaxWorkingSetSize, for a game that fills whatever it is told it has; MULLION_BUDGET_FACTOR=f (0.25 to
// 0.95) makes it f, and the lower budgets of pressure scale from it
uint64_t Budget(WMT::Device device);

// whether the budget is lowered for memory pressure (Budget), when nothing more is held back for reuse
bool Short(WMT::Device device);

// macOS's memory pressure (kern.memorystatus_vm_pressure_level): 1 normal, 2 warning, 4 critical. Asked of macOS at
// most every 250 ms
uint64_t Pressure();

// the pressure governor gives memory back while macOS runs short of it, at
// warning pressure or worse: the texture pools empty at once instead of after their 2 seconds, and the residency
// heartbeat stops asking for an idle game's memory to stay wired. Governing is whether that applies now
bool Governing();

// events set when the budget changes (DXGI's RegisterVideoMemoryBudgetChangeNotificationEvent), and once when
// registered, as Windows does. A thread watches the budget while any is registered
uint32_t RegisterBudgetEvent(WMT::Device device, void *event);
void UnregisterBudgetEvent(uint32_t cookie);

// on macOS 26 and earlier, making more than recommendedMaxWorkingSetSize resident can panic the kernel.
// on macOS 27+ we must not reject allocations against raw currentAllocatedSize(), because Metal still counts
// evicted (non-resident) D3D12 heaps in currentAllocatedSize() and causes false E_OUTOFMEMORY aborts in UE5
inline bool
LimitApplies() {
  return OverLimitPanics() && workaround::Enabled(workaround::Id::MemoryLimit);
}

inline bool
AdmitBytes(WMT::Device device, uint64_t bytes) {
  const uint64_t limit = Limit(device);
  if (bytes <= limit && device.currentAllocatedSize() <= limit - bytes)
    return true;
  workaround::Acted(workaround::Id::MemoryLimit, "an allocation past 95% of the GPU's working set was refused");
  return false;
}

// sizing can cross into Metal
template <typename Size>
bool
Admit(WMT::Device device, Size &&size) {
  return !LimitApplies() || AdmitBytes(device, size());
}

// whether a texture of this description is made with lossy compression, the memory saver: MULLION_LOSSY_TEXTURES=1
// (off by default; it trades some of a texture's precision for half its memory) on an Apple8 GPU or later, for a
// private texture of a half or float format (RGBA16F, R32F, RG16F...), the large targets of an HDR renderer, that Metal
// can compress so (an M6, macOS 27.3, with API validation: a color format of 8, 16 or 32 bits a channel, not packed,
// block-compressed, depth or stencil; nothing a shader writes, no view of another format; MSAA, arrays, 3D, cubes,
// mipmaps and textures placed in a heap all can). a 4096x4096 RGBA16F texture takes 64 MB instead of 128
// (tools/metal-bench/lossy.swift, d3d12_lossy_textures). an integer or normalized texture stays lossless: Metal's lossy
// compression changes nearly every texel of random data, in any format
bool Lossy(WMT::Device device, const WMTTextureInfo &info);

} // namespace mullion::memory
