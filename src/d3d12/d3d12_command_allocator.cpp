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

#include "d3d12_command_allocator.hpp"
#include "d3d12_heap_retry.hpp"
#include "com/com_pointer.hpp"
#include "mullion_diag.hpp"
#include <map>
#include <bit>

namespace mullion {

struct GPURecord {
  const char *bytes, *kind;
  size_t length, written_offset, written_length;
};
// a closed list's directory stays read-only while later lists are recorded
struct GPUListRecords {
  EncoderData *root;
  GPUListRecords *previous;
  std::unordered_map<EncoderData *, std::vector<GPURecord>> passes;
};
struct GPURecording {
  std::atomic<GPUListRecords *> head = nullptr;
  ~GPURecording() { Clear(); }
  void Clear() {
    for (auto list = head.exchange(nullptr); list;) {
      auto previous = list->previous;
      delete list;
      list = previous;
    }
  }
};
struct GPURecordChecks {
  struct Snapshot {
    GPURecord record;
    std::string label, bytes;
    uint64_t pass;
  };
  std::vector<Snapshot> snapshots;
  bool checked = false;
};
struct GPURecordTotals {
  mullion::mutex mutex;
  std::map<std::string, std::pair<uint64_t, uint64_t>> kinds;
};

std::shared_ptr<GPURecordTotals>
CreateGPURecordTotals() { return std::make_shared<GPURecordTotals>(); }

void
SnapshotGPURecords(
    const GPUListRecords *List, EncoderData *Pass, const std::string &Label, std::shared_ptr<GPURecordChecks> &Checks
) {
  if (!List)
    return;
  auto found = List->passes.find(Pass);
  if (found == List->passes.end())
    return;
  if (!Checks)
    Checks = std::make_shared<GPURecordChecks>();
  for (auto &record : found->second) {
    auto &snapshot = Checks->snapshots.emplace_back(record, Label, std::string(record.length, '\0'),
                                                   Pass->type == EncoderType::Null ? 0 : Pass->id);
    // predication may already be writing the excluded span
    memcpy(snapshot.bytes.data(), record.bytes, record.written_offset);
    auto end = record.written_offset + record.written_length;
    memcpy(snapshot.bytes.data() + end, record.bytes + end, record.length - end);
  }
}

void
CompareGPURecords(const std::shared_ptr<GPURecordChecks> &Checks, const std::shared_ptr<GPURecordTotals> &Totals) {
  if (!Checks)
    return;
  std::lock_guard<mullion::mutex> lock(Totals->mutex);
  if (std::exchange(Checks->checked, true))
    return;
  size_t changed = 0, first = 0, word = 0;
  uint32_t encoded = 0, current = 0;
  for (size_t i = 0; i < Checks->snapshots.size(); i++) {
    auto &snapshot = Checks->snapshots[i];
    auto &record = snapshot.record;
    auto at = std::mismatch(record.bytes, record.bytes + record.written_offset, snapshot.bytes.data()).first;
    if (at == record.bytes + record.written_offset) {
      auto end = record.written_offset + record.written_length;
      at = std::mismatch(record.bytes + end, record.bytes + record.length, snapshot.bytes.data() + end).first;
    }
    auto &totals = Totals->kinds[record.kind];
    totals.first++;
    if (at == record.bytes + record.length)
      continue;
    totals.second++;
    if (changed++ == 0) {
      first = i;
      word = (at - record.bytes) / sizeof(uint32_t);
      auto offset = word * sizeof(uint32_t), length = std::min(sizeof(uint32_t), record.length - offset);
      memcpy(&encoded, snapshot.bytes.data() + offset, length);
      memcpy(&current, record.bytes + offset, length);
    }
  }
  if (changed)
    ERR("D3D12 recording changed: ", Checks->snapshots[first].record.kind, "; pass ", Checks->snapshots[first].pass,
        " ", Checks->snapshots[first].label, "; word ", word, " encoded ", encoded, " current ", current, "; ", changed,
        " of ", Checks->snapshots.size(), " records differ");
}

void
ReportGPURecords(const std::shared_ptr<GPURecordTotals> &Totals) {
  uint64_t compared = 0, differed = 0;
  for (auto &[kind, totals] : Totals->kinds) {
    Logger::info(str::format(
        "D3D12 recording kind: ", kind, "; ", totals.first, " compared; ", totals.second, " differed"
    ));
    compared += totals.first, differed += totals.second;
  }
  Logger::info(str::format("D3D12 recording totals: ", compared, " compared; ", differed, " differed"));
}

void
MTLD3D12CommandAllocatorImpl::RecordGPUHeap(
    const void *Bytes, size_t Length, const char *Kind, size_t WrittenOffset, size_t WrittenLength, EncoderData *Pass
) {
  if (!Length || exhausted_)
    return;
  auto pass = Pass ? Pass : encoder_current ? encoder_current : encoder_last;
  auto root = &encoder_lists_.back();
  auto list = records_->head.load(std::memory_order_relaxed);
  if (!list || list->root != root) {
    list = new GPUListRecords{root, list, {}};
    records_->head.store(list, std::memory_order_release);
  }
  list->passes[pass].push_back({static_cast<const char *>(Bytes), Kind, Length, WrittenOffset, WrittenLength});
}

void
MTLD3D12CommandAllocatorImpl::ExcludeGPUWrite(const void *Bytes, size_t Offset, size_t Length) {
  auto list = records_->head.load(std::memory_order_relaxed);
  if (!list)
    return;
  auto found = list->passes.find(encoder_current);
  if (found == list->passes.end())
    return;
  auto &records = found->second;
  for (auto it = records.rbegin(); it != records.rend(); ++it)
    if (it->bytes == Bytes) {
      it->written_offset = Offset, it->written_length = Length;
      return;
    }
}

const GPUListRecords *
MTLD3D12CommandAllocatorImpl::GPURecordsFor(EncoderData *Root) {
  auto list = records_->head.load(std::memory_order_acquire);
  while (list && list->root != Root)
    list = list->previous;
  return list;
}

MTLD3D12CommandAllocatorImpl::~MTLD3D12CommandAllocatorImpl() {
  // what no submitted list still runs goes to the device's pool
  if (!pending) {
    for (auto &[key, unused] : icb_pool_)
      device_->indirect_command_buffers.Give(std::move(unused));
    for (auto &used : icb_)
      device_->indirect_command_buffers.Give(std::move(used));
  }
  ReleaseRuns(0);
  delete records_;
}

// ends the passes of a list, which hold what they draw with
static void
DiscardPasses(MTLD3D12Device *device, EncoderData *Root) {
  const bool named = device->NamesPasses();
  for (auto pass = std::exchange(Root->next, nullptr); pass;) {
    auto next = pass->next;
    if (named)
      device->PassName(pass);
    switch (pass->type) {
    case EncoderType::Null:
    case EncoderType::Predicate:
    case EncoderType::Later:
    case EncoderType::Settle:
      break;
    case EncoderType::Upscale:
      reinterpret_cast<UpscaleEncoderData *>(pass)->~UpscaleEncoderData();
      break;
    case EncoderType::Clear:
    case EncoderType::Render:
      reinterpret_cast<RenderEncoderData *>(pass)->~RenderEncoderData();
      break;
    case EncoderType::Blit:
      reinterpret_cast<BlitEncoderData *>(pass)->~BlitEncoderData();
      break;
    case EncoderType::Compute:
    case EncoderType::ComputeParts:
      reinterpret_cast<ComputeEncoderData *>(pass)->~ComputeEncoderData();
      break;
    case EncoderType::AccelerationStructure:
      reinterpret_cast<AccelerationStructureEncoderData *>(pass)->~AccelerationStructureEncoderData();
      break;
    case EncoderType::Resolve:
      reinterpret_cast<ResolveEncoderData *>(pass)->~ResolveEncoderData();
      break;
    case EncoderType::ResolveTimestamps:
      reinterpret_cast<ResolveTimestampsData *>(pass)->~ResolveTimestampsData();
      break;
    }
    pass = next;
  }
}

void
MTLD3D12CommandAllocatorImpl::Discard(EncoderData *Root) {
  DiscardPasses(device_, Root);
}

struct MTLD3D12CommandAllocatorImpl::Retired {
  MTLD3D12Device *device;
  std::deque<EncoderData> lists;
  std::vector<RecordingArena::Run> commands, arguments;
  std::deque<std::vector<char>> spill;
  std::unique_ptr<GPURecording> records;
  std::vector<PooledICB> icbs;
  std::vector<Rc<Buffer>> sparse_clear_texels;
  BufferAliases buffer_aliases;
  std::vector<VisibilityWindow> visibility;
  std::vector<TempBuffer> depth_bounds_samples;
  std::vector<std::shared_ptr<AccelerationStructure>> acceleration_structures;
  std::vector<std::shared_ptr<const AccelerationStructureInputs>> acceleration_structure_inputs;
  std::vector<TempBuffer> temp_buffers;

  ~Retired() {
    for (auto &list : lists)
      DiscardPasses(device, &list);
    for (auto &run : commands)
      device->recording.commands.Release(run);
    for (auto &run : arguments)
      device->recording.arguments.Release(run);
    for (auto &icb : icbs)
      device->indirect_command_buffers.Give(std::move(icb));
  }
};

void
MTLD3D12CommandAllocatorImpl::Retire() {
  auto retired = std::make_shared<Retired>();
  retired->device = device_;
  // a deque's elements stay where they are when it is moved: the queues hold the lists' roots
  retired->lists = std::exchange(encoder_lists_, {});
  // the runs the lists recorded into; those kept from before them stay the allocator's
  for (auto [cursor, runs] :
       {std::pair{&cpu_cursor_, &retired->commands}, std::pair{&gpu_cursor_, &retired->arguments}}) {
    for (size_t i = 0; i < cursor->taken; i++)
      runs->push_back(cursor->runs[i].run);
    cursor->runs.erase(cursor->runs.begin(), cursor->runs.begin() + cursor->taken);
    cursor->space = {};
    cursor->taken = 0;
  }
  retired->spill = std::exchange(spill_, {});
  retired->records.reset(std::exchange(records_, records_ ? new GPURecording : nullptr));
  // the indirect command buffers the lists run go to the device's pool after them, not to the next lists
  for (auto &used : icb_)
    retired->icbs.push_back(std::move(used));
  icb_.clear();
  retired->sparse_clear_texels = std::exchange(sparse_clear_texels_, {});
  retired->buffer_aliases = std::exchange(buffer_aliases_, {});
  retired->visibility = std::exchange(visibility_, {});
  retired->depth_bounds_samples = std::exchange(depth_bounds_samples_, {});
  retired->acceleration_structures = std::exchange(acceleration_structures_, {});
  retired->acceleration_structure_inputs = std::exchange(acceleration_structure_inputs_, {});
  retired->temp_buffers = std::exchange(temp_buffers_, {});
  OutlastCommandQueues(device_, retired);
}

bool
MTLD3D12CommandAllocatorImpl::NewArgumentsBuffer(size_t Length) {
  auto &recording = device_->recording;
  WMTBufferInfo buffer_info;
  buffer_info.memory.set(recording.arguments.base);
  buffer_info.length = Length;
  buffer_info.options = WMTResourceHazardTrackingModeUntracked;
  WMT::Reference<WMT::Buffer> buffer = device_->GetMTLDevice().newBuffer(buffer_info);
  if (!buffer) {
    ERR("CommandAllocator: failed to allocate gpu buffer");
    return false;
  }
  // resident with the device's, as a list may use addresses in any of them, not only the one it binds
  device_->RegisterResidency(buffer);
  recording.buffers.push_back({std::move(buffer), buffer_info.gpu_address, Length});
  return true;
}

// an exhausted arena cuts the list off at Close. each later request still needs distinct spill space:
// appending a command to a pass in the same spill space would overwrite the pass.
size_t
MTLD3D12CommandAllocatorImpl::AllocateRun(RecordingArena &arena, Cursor &cursor, size_t Length, size_t Alignment) {
  auto kept = std::find_if(cursor.runs.begin() + cursor.taken, cursor.runs.end(), [&](auto &unused) {
    return unused.run.length >= Length;
  });
  if (kept == cursor.runs.end()) {
    size_t held = 0;
    for (auto &has : cursor.runs)
      held += has.run.length;
    // a run starts at a block, which is aligned for anything recorded
    auto run = arena.Acquire(std::max(Length, std::min(held, kMostRun)));
    // an arena without that much in one piece may still have what is asked for
    if (!run && held > Length)
      run = arena.Acquire(Length);
    // what the GPU reads grows, and a list goes on in a buffer that covers its new run (GrowArguments)
    if (&arena == &device_->recording.arguments && Length <= RecordingArena::kSize) {
      for (size_t seen = arena.Usable(); !run && GrowArguments(seen); seen = arena.Usable())
        run = arena.Acquire(Length);
      if (run && run->offset + run->length > gpu_heap_buffer_length_)
        TakeLastArgumentsBuffer();
    }
    if (!run) {
      if (!std::exchange(exhausted_, true))
        ERR("CommandAllocator: the recording arena has no room for ", Length, " bytes more; the list is cut off");
      spill_.emplace_back(Length + Alignment);
      auto at = (size_t)spill_.back().data();
      return at + align_forward_adjustment((void *)at, Alignment) - (size_t)arena.base;
    }
    kept = cursor.runs.insert(cursor.runs.end(), {*run, resets_});
  }
  std::iter_swap(kept, cursor.runs.begin() + cursor.taken);
  auto &run = cursor.runs[cursor.taken++].run;
  cursor.space = {run.offset + Length, run.offset + run.length};
  return run.offset;
}

bool
MTLD3D12CommandAllocatorImpl::GrowArguments(size_t Seen) {
  auto &recording = device_->recording;
  std::lock_guard<mullion::mutex> lock(recording.mutex);
  // another allocator made it grow since
  if (recording.arguments.Usable() > Seen)
    return true;
  if (Seen >= RecordingArena::kSize)
    return false;
  auto usable = std::min(Seen * 2, RecordingArena::kSize);
  if (!NewArgumentsBuffer(usable))
    return false;
  // handed out only once a buffer covers it
  recording.arguments.Grow(usable);
  Logger::info(str::format("CommandAllocator: what the GPU reads of command lists grows to ", usable >> 20, " MB"));
  return true;
}

unsigned
MTLD3D12CommandAllocatorImpl::ArgumentsViews(ArgumentsView (&views)[kArgumentsViews]) {
  std::lock_guard<mullion::mutex> lock(device_->recording.mutex);
  unsigned count = 0;
  for (auto &buffer : device_->recording.buffers)
    views[count++] = {buffer.address, buffer.length};
  return count;
}

std::pair<obj_handle_t, uint64_t>
MTLD3D12CommandAllocatorImpl::ArgumentsAt(uint64_t Address) {
  std::lock_guard<mullion::mutex> lock(device_->recording.mutex);
  for (auto &buffer : device_->recording.buffers)
    if (Address - buffer.address < buffer.length)
      return {buffer.buffer, Address - buffer.address};
  return {gpu_heap_buffer_, Address - gpu_heap_buffer_address_};
}

void
MTLD3D12CommandAllocatorImpl::TakeLastArgumentsBuffer() {
  std::lock_guard<mullion::mutex> lock(device_->recording.mutex);
  auto &last = device_->recording.buffers.back();
  gpu_heap_buffer_ = last.buffer, gpu_heap_buffer_address_ = last.address, gpu_heap_buffer_length_ = last.length;
}

void
MTLD3D12CommandAllocatorImpl::ReleaseRuns(uint64_t Idle) {
  for (auto &list : encoder_lists_)
    Discard(&list);
  encoder_lists_.clear();
  if (records_)
    records_->Clear();
  resets_++;
  for (auto [arena, cursor] : {std::pair{&device_->recording.commands, &cpu_cursor_},
                              std::pair{&device_->recording.arguments, &gpu_cursor_}}) {
    for (size_t i = 0; i < cursor->taken; i++)
      cursor->runs[i].used = resets_;
    std::erase_if(cursor->runs, [&](auto &kept) {
      if (resets_ - kept.used < Idle)
        return false;
      arena->Release(kept.run);
      return true;
    });
    cursor->space = {};
    cursor->taken = 0;
  }
}

MTLD3D12CommandAllocatorImpl::MTLD3D12CommandAllocatorImpl(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type) :
    MTLD3D12Pageable<MTLD3D12CommandAllocator>(pDevice),
    type_(Type),
    records_(diag::errors ? new GPURecording : nullptr),
    clear_uav_(device_->GetMTLDevice(), *this),
    transcode_feedback_(*this),
    clear_rtv_(device_->GetLib(), *this) {}

HRESULT
CreateCommandAllocator(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandAllocator) {
  switch (Type) {
  case D3D12_COMMAND_LIST_TYPE_DIRECT:
  case D3D12_COMMAND_LIST_TYPE_BUNDLE:
  case D3D12_COMMAND_LIST_TYPE_COMPUTE:
  case D3D12_COMMAND_LIST_TYPE_COPY:
    break;
  default:
    return FAIL(E_INVALIDARG);
  }
  auto command_allocator = Com(new MTLD3D12CommandAllocatorImpl(pDevice, Type));
  HRESULT hr = command_allocator->Initialize();
  if (FAILED(hr))
    return hr;
  return command_allocator->QueryInterface(riid, ppCommandAllocator);
}

HRESULT
MTLD3D12CommandAllocatorImpl::Initialize() {

  // the device's arenas, and the first Metal buffer over what the GPU reads: there from the first allocator on
  auto &recording = device_->recording;
  {
    std::lock_guard<mullion::mutex> lock(recording.mutex);
    if (!recording.commands.Initialize() || !recording.arguments.Initialize(kFirstArguments))
      return FAIL(E_OUTOFMEMORY);
    if (recording.buffers.empty() && !NewArgumentsBuffer(recording.arguments.Usable()))
      return E_FAIL;
    if (!recording.zeros && !(recording.zeros = recording.arguments.Acquire(1)))
      return FAIL(E_OUTOFMEMORY);
    auto &last = recording.buffers.back();
    gpu_heap_buffer_ = last.buffer, gpu_heap_buffer_address_ = last.address, gpu_heap_buffer_length_ = last.length;
  }
  cpu_heap_ = recording.commands.base, gpu_heap_ = recording.arguments.base;
  ReleaseRuns(kIdleResets);
  exhausted_ = false;
  spill_.clear();

  encoder_current = nullptr;
  encoder_last = nullptr;
  encoder_count_ = 0;

  // the pool keeps only what the last use made, so it grows with a use and never past it; what that use left unused
  // goes to the device's, for another allocator
  for (auto &[key, unused] : icb_pool_)
    device_->indirect_command_buffers.Give(std::move(unused));
  icb_pool_.clear();
  for (auto &used : icb_)
    icb_pool_.emplace(used.key, std::move(used));
  icb_.clear();
  sparse_clear_texels_.clear();
  buffer_aliases_.clear();
  // the lists that counted in the windows have completed (Reset): Metal has stored their counts
  std::erase_if(visibility_, [](auto &window) { return !window; });
  visibility_kept_ = std::exchange(visibility_, {});
  visibility_used_ = kVisibilityWindow;
  depth_bounds_samples_.clear();
  acceleration_structures_.clear();
  acceleration_structure_inputs_.clear();

  // keep the last temporary buffer only if the previous recordings used at least half its size
  if (!temp_buffers_.empty() && 2 * temp_used_ >= temp_buffers_.back().length && !memory::Governing())
    temp_buffers_.erase(temp_buffers_.begin(), temp_buffers_.end() - 1);
  else
    temp_buffers_.clear();
  temp_offset_ = temp_used_ = 0;

  return S_OK;
}

std::tuple<WMT::Buffer, uint64_t>
MTLD3D12CommandAllocatorImpl::AllocateTempBuffer(uint64_t Size, size_t Alignment, uint64_t *address) {
  if (!Size)
    return {};
  uint64_t at = align(temp_offset_, Alignment);
  uint64_t capacity = temp_buffers_.empty() ? 0 : temp_buffers_.back().length;
  if (at > capacity || Size > capacity - at) {
    auto device = device_->GetMTLDevice();
    WMTBufferInfo info{Size, WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModePrivate};
    auto admit = [&] { return memory::Admit(device, [&] { return info.length; }); };
    WMT::Reference<WMT::Buffer> buffer;
    // doubling is optional. a build that fits on its own must survive a failed growth attempt.
    if (capacity <= device_->max_buffer_length / 2 && 2 * capacity > Size && !memory::Governing()) {
      info.length = 2 * capacity;
      if (admit())
        buffer = device.newBuffer(info);
    }
    if (!buffer && Size <= device_->max_buffer_length) {
      info.length = Size;
      buffer = AllocateHeap(admit, [&] { return device.newBuffer(info); }, [&] { device_->DrainPools(); });
    }
    if (!buffer) {
      exhausted_ = true;
      return {};
    }
    temp_buffers_.push_back({std::move(buffer), info.length, info.gpu_address});
    at = 0;
  }
  temp_offset_ = at + Size;
  temp_used_ += Size;
  if (address)
    *address = temp_buffers_.back().address + at;
  return {temp_buffers_.back().buffer, at};
}

HRESULT
STDMETHODCALLTYPE
MTLD3D12CommandAllocatorImpl::QueryInterface(REFIID riid, void **ppvObject) {
  return QueryObject<MTLD3D12DeviceChild, ID3D12CommandAllocator, ID3D12Pageable>(
      this, "D3D12CommandAllocator", riid, ppvObject
  );
}

HRESULT STDMETHODCALLTYPE
MTLD3D12CommandAllocatorImpl::Reset() {
  if (encoder_last)
    return FAIL(E_FAIL);
  // "the runtime will not allow a reset while a command list is still being executed": the lists' recording is what
  // the queues' threads still encode and the GPU still reads. Windows' drivers survive the reset and applications
  // rely on that, so the recording stays for the work the queues have, and the allocator starts again without it:
  // waiting for that work here could wait for a fence this thread is to signal
  if (pending) {
    ERR("CommandAllocator: Reset while ", pending.load(), " of its submitted lists have not completed");
    Retire();
  }

  return Initialize();
};

// runs the signature's resolver over the commands; the caller fills in what it reads
IndirectComputeCommandData *
MTLD3D12CommandAllocatorImpl::EncodeComputeResolver(MTLD3D12CommandSignature *pCmdSig, size_t MaxCount) {
  auto [Ptr, Offset] = AllocateGPUHeap(sizeof(IndirectComputeCommandData), 16);
  if (records_)
    RecordGPUHeap(Ptr, offsetof(IndirectComputeCommandData, execution_range), "indirect dispatch");
  auto data = new (Ptr) IndirectComputeCommandData{};
  data->max_count = MaxCount;

  pCmdSig->BindResolver(EncodeComputeCommand<wmtcmd_compute_setpso>());
  if (device_->NamesPasses())
    device_->NamePass(encoder_current, "indirect resolver", pCmdSig->resolver);

  auto &cmd_argbuf_res = EncodeComputeCommand<wmtcmd_compute_setbuffer>();
  cmd_argbuf_res.type = WMTComputeCommandSetBuffer;
  cmd_argbuf_res.buffer = gpu_heap_buffer_;
  cmd_argbuf_res.offset = Offset;
  cmd_argbuf_res.index = 30;

  auto &cmd_dispatch_res = EncodeComputeCommand<wmtcmd_compute_dispatch>();
  cmd_dispatch_res.type = WMTComputeCommandDispatchThreads;
  cmd_dispatch_res.size = {std::max<size_t>(MaxCount, 1), 1, 1};
  OrderDispatches();
  return data;
}

// small buffers share size classes. from the device pool's entire budget up, reserve exactly the commands needed
WMT::IndirectCommandBuffer
MTLD3D12CommandAllocatorImpl::AcquireICB(WMTIndirectCommandBufferInfo &info, uint64_t count, WMTResourceOptions options) {
  const bool large = count >= MTLD3D12Device::IndirectCommandBuffers::kCommands;
  const uint64_t capacity = large ? count : std::bit_ceil(std::max<uint64_t>(count, 1));
  WMTIndirectCommandBufferInfo kind = info;
  kind.padding_bits = 0;
  kind.padding = 0;
  kind.gpu_resource_id = 0;
  uint64_t key = std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char *>(&kind), sizeof(kind)));
  key ^= (capacity * 0x9e3779b97f4a7c15ull) ^ (uint64_t(options) << 56);
  if (large) {
    // resolvers for one render pass run together before it. only reuse across passes and order the new resolver
    // after the last draw. a closed list can still run on another queue
    for (auto &used : large_icbs_) {
      auto &prior = icb_[used.index];
      if (used.pass == encoder_current->id || !prior.Is(key, kind, capacity, options))
        continue;
      encoder_current->overlap = PassOverlap::Ordered;
      encoder_current->late = false;
      used.pass = encoder_current->id;
      info.gpu_resource_id = prior.gpu_resource_id;
      return prior.icb;
    }
  }
  PooledICB entry;
  bool pooled = false;
  for (auto [it, end] = icb_pool_.equal_range(key); it != end; ++it)
    if (it->second.Is(key, kind, capacity, options)) {
      entry = std::move(it->second);
      icb_pool_.erase(it);
      pooled = true;
      break;
    }
  if (!pooled)
    pooled = device_->indirect_command_buffers.Take(key, kind, capacity, options, entry);
  if (!pooled) {
    entry.icb = device_->GetMTLDevice().newIndirectCommandBuffer(info, capacity, options);
    if (!entry.icb)
      return {};
    entry.gpu_resource_id = info.gpu_resource_id;
    entry.key = key;
    entry.kind = kind;
    entry.capacity = capacity;
    entry.options = options;
  }
  info.gpu_resource_id = entry.gpu_resource_id;
  WMT::IndirectCommandBuffer icb = entry.icb;
  if (large)
    large_icbs_.push_back({icb_.size(), encoder_current->id});
  icb_.push_back(std::move(entry));
  return icb;
}

wmtcmd_compute_setpso *
MTLD3D12CommandAllocatorImpl::EncodeIndirectComputeCommand(IndirectDispatch &dispatch, MTLD3D12ComputePipelineState *pPSO) {
  auto &[pCmdSig, MaxCount, arguments] = dispatch;
  WMTIndirectCommandBufferInfo info{};
  info.inherit_buffers = !pCmdSig->UpdateRootArguments;
  info.inherit_pso = 1;
  info.type = WMTIndirectCommandTypeConcurrentDispatch;
  info.max_kernel_buffer_binding = pCmdSig->KernelBufferBindCount;

  auto icb = AcquireICB(info, MaxCount, WMTResourceStorageModeShared);
  if (!icb)
    return nullptr;

  auto &cmd_use_icb = EncodeComputeCommand<wmtcmd_compute_useresource>();
  cmd_use_icb.type = WMTComputeCommandUseResource;
  cmd_use_icb.usage = WMTResourceUsageRead | WMTResourceUsageWrite;
  cmd_use_icb.resource = icb;

  auto data = EncodeComputeResolver(pCmdSig, MaxCount);
  data->cmd_buf = info.gpu_resource_id;
  data->tgsize_x = pPSO->threadgroup_size.width;
  data->tgsize_y = pPSO->threadgroup_size.height;
  data->tgsize_z = pPSO->threadgroup_size.depth;

  // the generated commands inherit the application's pipeline after the resolver's barrier
  auto &binding = EncodeComputeCommand<wmtcmd_compute_setpso>();

  auto &cmd = EncodeComputeCommand<wmtcmd_compute_executecommands_indirect>();
  cmd.type = WMTComputeCommandExecuteCommandsInBufferIndirect;
  cmd.indirect_command_buffer = icb;
  cmd.indirect_buffer = gpu_heap_buffer_;
  cmd.indirect_buffer_offset = reinterpret_cast<char *>(data) - static_cast<char *>(gpu_heap_) +
                               offsetof(IndirectComputeCommandData, execution_range);

  arguments = data;
  return &binding;
}

IndirectRenderCommandData *
MTLD3D12CommandAllocatorImpl::EncodeIndirectRenderCommand(
    MTLD3D12CommandSignature *pCmdSig, MTLD3D12GraphicsPipelineState *pPSO, size_t MaxCount, bool tessellation,
    bool statistics_cuts, bool runs_max_count, FragmentBindings fragment
) {
  // for a tessellated, geometry or mesh command (`tessellation`) the resolver leaves an IndirectMeshDraw, and the
  // caller draws each: mesh commands in indirect command buffers come only with Apple9 GPUs, and one way serves all
  bool draws = tessellation;
  WMTIndirectCommandBufferInfo info;
  info.inherit_buffers = !pCmdSig->BindsBuffers() && !pPSO->bind_vertex_base;
  info.inherit_pso = 1;
  info.inherit_cull_mode = 1;
  info.inherit_fill_mode = 1;
  info.inherit_front_facing = 1;
  info.inherit_depth_bias = 1;
  info.inherit_depth_clip_mode = 1;
  info.inherit_depth_stencil_state = 1;
  info.support_color_attachment_mapping = 0;
  info.support_dynamic_attribute_stride = 0;
  info.support_ray_tracing = 0;
  info.type = pCmdSig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? WMTIndirectCommandTypeDrawIndexed
                                                                                 : WMTIndirectCommandTypeDraw;
  // a command that binds its own buffers binds a view instanced pipeline's view too: Metal keeps room in every command
  // for each binding up to the last
  uint32_t views = pPSO->view_count ? SM50_BINDING_INDEX_VIEW_INSTANCE + 1 : 0;
  info.max_vertex_buffer_binding = info.inherit_buffers ? 0 : std::max(pCmdSig->VertexBufferBindCount, views);
  info.max_fragment_buffer_binding =
      info.inherit_buffers ? 0 : std::max({pCmdSig->FragmentBufferBindCount, views, fragment.count});
  info.max_object_buffer_binding = 0;
  info.max_mesh_buffer_binding = 0;
  info.max_kernel_buffer_binding = 0;
  info.max_kernel_threadgroup_memory_binding = 0;
  info.max_object_threadgroup_memory_binding = 0;
  info.gpu_resource_id = 0;

  // room for kIndexedCommands commands per indexed command of an ordinary pipeline: its draw, and past all the draws,
  // its extra commands, should it have any (IndirectRenderCommandData::zeros, extras_claimed)
  const uint64_t each = !tessellation && pCmdSig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                            ? kIndexedCommands
                            : 1;
  WMT::IndirectCommandBuffer icb;
  if (!draws && !(icb = AcquireICB(info, MaxCount * each, WMTResourceStorageModePrivate)))
    return nullptr;

  auto [Ptr, Offset] = AllocateGPUHeap(sizeof(IndirectRenderCommandData), 16);
  if (records_)
    RecordGPUHeap(Ptr, offsetof(IndirectRenderCommandData, execution_range), "indirect draw");

  auto data = reinterpret_cast<IndirectRenderCommandData *>(Ptr);

  data->cmd_buf = draws ? 0 : info.gpu_resource_id;
  data->fragment_inputs = fragment.inputs;
  data->max_count = MaxCount;

  {
    // populated outside
    data->max_count_buffer = 0;
    data->argument_buffer = 0;
    data->rootsig_qwords = 0;
    data->rootsig_qwords_stride = 0;
    data->static_samplers = 0;
    data->vertex_buffer = 0;
    data->vertex_argbuf_stride = 0;
    data->primitive_type = 0;
    data->index_buffer = 0;
    data->index_buffer_format = {};
    data->index_buffer_view = 0;
    data->control_points = 0;
    data->threads_per_patch = pPSO->threads_per_patch;
    data->tessellation_parts = pPSO->tessellation_parts;
    data->vertex_slots = pPSO->slot_mask;
    data->bind_vertex_base = pPSO->bind_vertex_base;
    data->geometry_threads = 0;
    data->geometry_increment = 0;
    data->geometry_max_warps = 0;
    data->pixel_statistics = data->statistics = 0;
    data->statistics_first = data->statistics_step = data->statistics_cut = data->statistics_cuts = 0;
    for (unsigned i = 0; i < 3; i++) {
      data->object_threads[i] = pPSO->mesh_shader ? pPSO->object_threads[i] : 0;
      data->mesh_threads[i] = pPSO->mesh_shader ? pPSO->mesh_threads[i] : 0;
    }
  }

  auto &zeros = *device_->recording.zeros;
  data->zeros = each > 1 ? gpu_heap_buffer_address_ + zeros.offset : 0;
  data->zero_count = zeros.length / sizeof(uint16_t);
  // the resolver's last thread runs the extras an execution claims, and leaves the counts at zero for the next
  data->extras_claimed = data->extras_done = 0;
  data->draws = 0;
  data->rootsig_base = data->vertex_base = 0;
  data->so_targets = data->so_scratch_size = data->so_invocations = data->so_workloads = data->so_lacked = 0;
  if (draws) {
    auto [records, at] = AllocateGPUHeap(MaxCount * sizeof(IndirectMeshDraw), alignof(IndirectMeshDraw));
    memset(records, 0, MaxCount * sizeof(IndirectMeshDraw));
    data->draws = gpu_heap_buffer_address_ + at;
  }

  // a word for each command, which its resolver thread writes, for the queue to read when the pass completes
  auto omitted = [&](bool scratch) {
    size_t words = std::max<size_t>(MaxCount, 1);
    auto [word, offset] = AllocateGPUHeap(words * sizeof(uint32_t), alignof(uint32_t));
    memset(word, 0, words * sizeof(uint32_t));
    auto render = static_cast<RenderEncoderData *>(encoder_current);
    render->omitted = new (AllocateCPUHeap(sizeof(RenderEncoderData::Omitted), alignof(RenderEncoderData::Omitted)))
        RenderEncoderData::Omitted{gpu_heap_buffer_, offset, words, render->omitted, scratch};
    return gpu_heap_buffer_address_ + offset;
  };
  data->omitted = 0;
  if (draws && !pPSO->threads_per_patch && !pPSO->mesh_shader)
    data->omitted = omitted(false);
  if (draws && pPSO->stream_output)
    data->so_lacked = omitted(true);
  data->most = 0;
  if (diag::errors) {
    auto [words, offset] = AllocateGPUHeap(kMostWords * sizeof(uint32_t), sizeof(uint32_t));
    memset(words, 0, kMostWords * sizeof(uint32_t));
    data->most = gpu_heap_buffer_address_ + offset;
    auto render = static_cast<RenderEncoderData *>(encoder_current);
    render->most = new (AllocateCPUHeap(sizeof(RenderEncoderData::Most), alignof(RenderEncoderData::Most)))
        RenderEncoderData::Most{static_cast<const uint32_t *>(words), data, render->most};
  }

  // the signature's resolver writes the commands in a compute pass before the render pass, which then runs them: a
  // pass that ran what one of its own draws was still writing ran half-written commands now and then
  pCmdSig->BindResolver(EncodeBeforeRender<wmtcmd_compute_setpso>());

  auto &cmd_argbuf_res = EncodeBeforeRender<wmtcmd_compute_setbuffer>();
  cmd_argbuf_res.type = WMTComputeCommandSetBuffer;
  cmd_argbuf_res.buffer = gpu_heap_buffer_;
  cmd_argbuf_res.offset = Offset;
  cmd_argbuf_res.index = 30;

  if (!draws) {
    auto &cmd_write_icb = EncodeBeforeRender<wmtcmd_compute_useresource>();
    cmd_write_icb.type = WMTComputeCommandUseResource;
    cmd_write_icb.usage = WMTResourceUsageWrite;
    cmd_write_icb.resource = icb;
  }

  if (statistics_cuts) {
    auto pipeline = pCmdSig->StatisticsResolver();
    auto &set = EncodeBeforeRender<wmtcmd_compute_setpso>();
    set.type = WMTComputeCommandSetPSO;
    set.pso = pipeline;
    set.threadgroup_size = {pipeline.threadExecutionWidth(), 1, 1};
    auto &scan = EncodeBeforeRender<wmtcmd_compute_dispatch>();
    scan.type = WMTComputeCommandDispatch;
    scan.size = {MaxCount, 1, 1};
    pCmdSig->BindResolver(EncodeBeforeRender<wmtcmd_compute_setpso>());
  }

  auto &cmd_dispatch_res = EncodeBeforeRender<wmtcmd_compute_dispatch>();
  cmd_dispatch_res.type = WMTComputeCommandDispatchThreads;
  cmd_dispatch_res.size = {std::max<size_t>(MaxCount, 1), 1, 1};

  if (draws)
    return data;

  auto &cmd_use_icb = EncodeRenderCommand<wmtcmd_render_useresource>();
  cmd_use_icb.type = WMTRenderCommandUseResource;
  cmd_use_icb.stages = WMTRenderStageVertex;
  cmd_use_icb.usage = WMTResourceUsageRead;
  cmd_use_icb.resource = icb;

  // Metal 4's shader validation zeroes the loads of a render pass's commands run with a range the GPU reads (#165): a
  // range known now needs none
  if (runs_max_count) {
    auto &cmd = EncodeRenderCommand<wmtcmd_render_executecommands>();
    cmd.type = WMTRenderCommandExecuteCommandsInBuffer;
    cmd.indirect_command_buffer = icb;
    cmd.location = 0;
    cmd.length = MaxCount;
    return data;
  }

  auto &cmd = EncodeRenderCommand<wmtcmd_render_executecommands_indirect>();
  cmd.type = WMTRenderCommandExecuteCommandsInBufferIndirect;
  cmd.indirect_command_buffer = icb;
  cmd.indirect_buffer = gpu_heap_buffer_;
  cmd.indirect_buffer_offset = Offset + offsetof(IndirectRenderCommandData, execution_range);


  return data;
}

template <>
WMT::Reference<WMT::ComputePipelineState>
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::getComputePipeline(std::string name) {
  return ctx.device_->GetLib().ComputePipeline(name);
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::startComputePass() {
  if (ctx.share_compute_ && ctx.encoder_current && ctx.encoder_current->type == EncoderType::Compute) {
    ctx.OrderDispatches();
    return;
  }
  ctx.InvalidateCurrentPass();
  auto compute = ctx.AllocatePass<ComputeEncoderData>();
  compute->type = EncoderType::Compute;
  compute->cmd_head.type = WMTComputeCommandNop;
  compute->cmd_head.next.set(0);
  compute->cmd_tail = (wmtcmd_base *)&compute->cmd_head;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::endPass() {
  if (ctx.share_compute_ && ctx.encoder_current && ctx.encoder_current->type == EncoderType::Compute) {
    ctx.OrderDispatches();
    return;
  }
  ctx.InvalidateCurrentPass();
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::startBlitPass() {
  auto blit = ctx.AllocatePass<BlitEncoderData>();
  blit->type = EncoderType::Blit;
  blit->cmd_head.type = WMTBlitCommandNop;
  blit->cmd_head.next.set(0);
  blit->cmd_tail = (wmtcmd_base *)&blit->cmd_head;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeBuffer(
    uint32_t index, WMT::Buffer buffer, uint64_t offset, WMTComputeCommandType type
) {
  auto &cmd = ctx.EncodeComputeCommand<wmtcmd_compute_setbuffer>();
  cmd.type = type;
  cmd.buffer = buffer;
  cmd.offset = offset;
  cmd.index = index;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputePSO(WMT::ComputePipelineState pso, WMTSize tgsize) {
  auto &setpso = ctx.EncodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = pso;
  setpso.threadgroup_size = tgsize;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::dispatch(WMTSize size) {
  auto &dispatch = ctx.EncodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = size;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeTexture(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, int flags
) {
  auto &dst_ = texture->view(viewId);
  auto &settex = ctx.EncodeComputeCommand<wmtcmd_compute_settexture>();
  settex.type = WMTComputeCommandSetTexture;
  settex.texture = dst_.texture;
  settex.index = index;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeTexelBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint64_t viewId, int flags, uint64_t &first
) {
  auto [dst_, texel] = buffer->view_(viewId, buffer->current(), first);
  first = texel;
  auto &settexbuf = ctx.EncodeComputeCommand<wmtcmd_compute_settexture>();
  settexbuf.type = WMTComputeCommandSetTexture;
  settexbuf.texture = dst_.texture;
  settexbuf.index = index;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint64_t offset, uint32_t length, int flags
) {
  auto dst_ = buffer->current();
  auto &setbuf = ctx.EncodeComputeCommand<wmtcmd_compute_setbuffer>();
  setbuf.type = WMTComputeCommandSetBuffer;
  setbuf.buffer = dst_->buffer();
  setbuf.index = index;
  setbuf.offset = 0; // the `offset` and `length` parameter of this function are just for (potential) hazard tracking,
                     // which we don't need here
}

template <>
void *
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.EncodeComputeCommand<wmtcmd_compute_setbytes>();
  setmeta.type = WMTComputeCommandSetBytes;
  void *temp = ctx.AllocateCPUHeap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

bool
MTLD3D12CommandAllocatorImpl::CopyD24(
    bool to_float, WMT::Buffer src, uint64_t src_offset, UINT src_pitch, WMT::Buffer dst,
    uint64_t dst_offset, UINT dst_pitch, WMTSize size
) {
  SimpleCommandContext<MTLD3D12CommandAllocatorImpl> ctx{*this};
  auto &pso = d24_copy_pso_[to_float];
  if (!pso)
    pso = ctx.getComputePipeline(to_float ? "cs_unpack_d24" : "cs_pack_d24");
  if (!pso || !src || !dst) {
    exhausted_ = true;
    return false;
  }
  ctx.endPass();
  ctx.startComputePass();
  ctx.setComputePSO(pso, {pso.threadExecutionWidth(), 1, 1});
  ctx.setComputeBuffer(0, src, src_offset);
  ctx.setComputeBuffer(1, dst, dst_offset, to_float ? WMTComputeCommandSetScratch : WMTComputeCommandSetBuffer);
  const UINT pitches[] = {src_pitch, dst_pitch};
  memcpy(ctx.setComputeBytes(2, sizeof(pitches)), pitches, sizeof(pitches));
  ctx.dispatch(size);
  ctx.endPass();
  ctx.startBlitPass();
  return true;
}

wmtcmd_compute_dispatch *
MTLD3D12CommandAllocatorImpl::CopyWords(
    WMT::Buffer src, uint64_t src_offset, WMT::Buffer dst, uint64_t dst_offset, uint64_t words
) {
  SimpleCommandContext<MTLD3D12CommandAllocatorImpl> ctx{*this};
  if (!copy_words_pso_)
    copy_words_pso_ = ctx.getComputePipeline("cs_copy_words");
  if (!copy_words_pso_) {
    exhausted_ = true;
    return nullptr;
  }
  ctx.startComputePass();
  ctx.setComputePSO(copy_words_pso_, {copy_words_pso_.threadExecutionWidth(), 1, 1});
  ctx.setComputeBuffer(0, src, src_offset);
  ctx.setComputeBuffer(1, dst, dst_offset);
  ctx.dispatch({words, 1, 1});
  auto dispatch = static_cast<ComputeEncoderData *>(encoder_current)->cmd_tail;
  ctx.endPass();
  return reinterpret_cast<wmtcmd_compute_dispatch *>(dispatch);
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::startRenderPass() {
  ctx.InvalidateCurrentPass();
  auto render = ctx.AllocatePass<RenderEncoderData>();
  render->type = EncoderType::Render;
  render->render_target_count = 0;
  render->render_target_width = 16384;
  render->render_target_height = 16384;
  render->render_target_array_length = 0;
  render->default_raster_sample_count = 1;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setColorAttachment(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, uint32_t depth_plane
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  encoder->colors[index].attachment = texture->view(viewId);
  encoder->colors[index].depth_plane = depth_plane;
  encoder->colors[index].load_action = WMTLoadActionLoad;
  encoder->colors[index].store_action = WMTStoreActionStore;
  encoder->render_target_count = std::max<uint32_t>(encoder->render_target_count, index + 1);
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->textureType() == WMTTextureType3D
                                            ? (texture->depth(viewId) - depth_plane)
                                            : texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setDepthStencilAttachment(
    const Rc<Texture> &texture, uint64_t viewId, uint32_t dsv_flag
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  if (dsv_flag & 1) {
    encoder->depth.attachment = texture->view(viewId);
    encoder->depth.load_action = WMTLoadActionLoad;
    encoder->depth.store_action = WMTStoreActionStore;
  }
  if (dsv_flag & 2) {
    encoder->stencil.attachment = texture->view(viewId);
    encoder->stencil.load_action = WMTLoadActionLoad;
    encoder->stencil.store_action = WMTStoreActionStore;
  }
  encoder->dsv_planar_flags = dsv_flag;
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setRenderPSO(WMT::RenderPipelineState pso) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setpso>();
  cmd.type = WMTRenderCommandSetPSO;
  cmd.pso = pso;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setViewport(WMTViewport viewport) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setviewport>();
  cmd.type = WMTRenderCommandSetViewport;
  cmd.viewport = viewport;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setDepthStencilState(WMT::DepthStencilState dsso) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
  cmd.type = WMTRenderCommandSetDepthStencilState;
  cmd.depth_stencil_state = dsso;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setScissorRect(WMTScissorRect rect) {
  // Metal wants a scissor within the pass
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  rect.x = std::min<uint64_t>(rect.x, encoder->render_target_width);
  rect.y = std::min<uint64_t>(rect.y, encoder->render_target_height);
  rect.width = std::min<uint64_t>(rect.width, encoder->render_target_width - rect.x);
  rect.height = std::min<uint64_t>(rect.height, encoder->render_target_height - rect.y);
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setscissorrect>();
  cmd.type = WMTRenderCommandSetScissorRect;
  cmd.scissor_rect = rect;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setStencilReference(uint8_t stencil_ref) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setstencilref>();
  cmd.type = WMTRenderCommandSetStencilRef;
  cmd.stencil_ref = cmd.back_stencil_ref = stencil_ref;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setFragmentTexture(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId
) {
  auto &settex = ctx.EncodeRenderCommand<wmtcmd_render_settexture>();
  settex.type = WMTRenderCommandSetFragmentTexture;
  settex.texture = texture->view(viewId).texture;
  settex.index = index;
}

template <>
void *
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setFragmentBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.EncodeRenderCommand<wmtcmd_render_setbytes>();
  setmeta.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx.AllocateCPUHeap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::draw(
    WMTPrimitiveType primitive, uint32_t vertex_start, uint32_t vertex_count, int32_t base_instance,
    uint32_t instance_count
) {
  auto &draw = ctx.EncodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = primitive;
  draw.vertex_start = vertex_start;
  draw.vertex_count = vertex_count;
  draw.base_instance = base_instance;
  draw.instance_count = instance_count;
}

void
MTLD3D12CommandAllocatorImpl::SyncPlanes(const Rc<Texture> &texture, UINT first, UINT count, bool to_samples) {
  SimpleCommandContext<MTLD3D12CommandAllocatorImpl> ctx{*this};
  auto &planes = texture->planes;
  auto format = MTLGetTexelBitsFormat(texture->pixelFormat());
  // where Metal has half of D3D's samples, each of its samples stands for two (RasterSampleCount)
  struct {
    uint32_t samples, shift, first_slice;
  } args{planes->plane_count, planes->plane_count > texture->sampleCount(), first};
  TextureViewDescriptor samples_desc{format, WMTTextureType2DMultisampleArray, 0, 1, first, count};
  TextureViewDescriptor planes_desc{format, WMTTextureType2DArray, 0, 1, 0, planes->arrayLength()};
  auto samples = texture->createView(samples_desc), layers = planes->createView(planes_desc);
  if (to_samples) {
    auto pso = device_->GetLib().PlanesPipeline(format, texture->sampleCount());
    if (!pso) {
      exhausted_ = true;
      return;
    }
    ctx.startRenderPass();
    ctx.setColorAttachment(0, texture, samples, 0);
    ctx.setRenderPSO(pso);
    ctx.setViewport({0.0, 0.0, (double)texture->width(), (double)texture->height(), 0.0, 1.0});
    ctx.setFragmentTexture(0, planes, layers);
    memcpy(ctx.setFragmentBytes(kCustomBufferArgumentIndex0, sizeof(args)), &args, sizeof(args));
    ctx.draw(WMTPrimitiveTypeTriangle, 0, 3, 0, count);
  } else {
    auto pso = ctx.getComputePipeline("cs_samples_to_planes");
    if (!pso) {
      exhausted_ = true;
      return;
    }
    ctx.startComputePass();
    ctx.setComputePSO(pso, {8, 8, 1});
    ctx.setComputeTexture(0, texture, samples, 0);
    ctx.setComputeTexture(1, planes, layers, 0);
    memcpy(ctx.setComputeBytes(0, sizeof(args)), &args, sizeof(args));
    ctx.dispatch({texture->width(), texture->height(), count * planes->plane_count});
  }
  ctx.endPass();
}

MTLD3D12CommandAllocatorImpl::StatisticsSlot
MTLD3D12CommandAllocatorImpl::NextStatisticsSlot() {
  auto render = static_cast<RenderEncoderData *>(encoder_current);
  auto block = render->statistics_last;
  bool first = false;
  if (!block || block->used == block->capacity) {
    uint32_t capacity = block ? std::min(block->capacity * 2, StatisticsBlock::kCapacity) : StatisticsBlock::kFirstCapacity;
    auto size = sizeof(PipelineStatisticsResult) * capacity;
    auto [mapped, offset] = AllocateGPUHeap(size, alignof(PipelineStatisticsResult));
    if (records_)
      RecordGPUHeap(mapped, size, "draw statistics", 0, size);
    auto made = new (AllocateCPUHeap(sizeof(StatisticsBlock), alignof(StatisticsBlock)))
        StatisticsBlock{obj_handle_t(gpu_heap_buffer_), offset, gpu_heap_buffer_address_ + offset, 0, capacity, nullptr};
    (block ? block->next : render->statistics) = made;
    render->statistics_last = block = made;
    first = true;
  }
  auto index = block->used++;
  auto at = sizeof(PipelineStatisticsResult) * index;
  return {block->buffer, block->offset + at, block->address + at, first};
}

// a pass's draws' statistics counters start at zero when it runs, whether the list is run once or again: the kernels
// are in the commands, ahead of the pass, and one barrier shows the zeros to the pass
void
MTLD3D12CommandAllocatorImpl::FinishStatistics(RenderEncoderData *Render) {
  auto pipeline = device_->GetLib().ComputePipeline("zero_pipeline_statistics");
  for (auto block = std::exchange(Render->statistics, nullptr); block; block = block->next) {
    auto &set = EncodeBeforeRender<wmtcmd_compute_setpso>();
    set.type = WMTComputeCommandSetPSO;
    set.pso = pipeline;
    set.threadgroup_size = {64, 1, 1};
    auto &buffer = EncodeBeforeRender<wmtcmd_compute_setbuffer>();
    buffer.type = WMTComputeCommandSetBuffer;
    buffer.buffer = block->buffer;
    buffer.offset = block->offset;
    buffer.index = 0;
    auto &zero = EncodeBeforeRender<wmtcmd_compute_dispatch>();
    zero.type = WMTComputeCommandDispatchThreads;
    zero.size = {block->used, 1, 1};
  }
  Render->statistics_last = nullptr;
  auto &barrier = EncodeBeforeRender<wmtcmd_compute_memory_barrier>();
  barrier.type = WMTComputeCommandMemoryBarrier;
  barrier.scope = WMTBarrierScopeBuffers;
}

}; // namespace mullion
