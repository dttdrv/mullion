// vkd3d-proton's test_copy_block_spam shape, with fresh data and a full readback after each timed submission.
// https://github.com/HansKristian-Work/vkd3d-proton/blob/f5210c1/tests/d3d12_copy.c#L4625
#include "../d3d12/d3d12_test.hpp"
#include <chrono>
#include <charconv>
#include <string_view>
using Clock = std::chrono::steady_clock;
static double
elapsed(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

constexpr auto sampled = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

struct Grid {
  UINT width, block, patterns;
  bool barriers;
  // zero patterns selects boxes in a single full-size image. otherwise cycle through independent tiles.
  const UINT edge = patterns ? block : width;
  static constexpr UINT
  aligned(UINT size, UINT alignment) {
    return (size + alignment - 1) & ~(alignment - 1);
  }
  const UINT pitch = aligned(edge * sizeof(UINT16), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
  const UINT stride = aligned(pitch * edge, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
  const UINT64 upload_size = UINT64(stride) * (patterns ? patterns : 1),
               image_size = UINT64(width) * width * sizeof(UINT16);

  UINT
  slot(UINT x, UINT y) const {
    return patterns ? ((x / block) * 23u + (y / block) * 17u) % patterns : 0u;
  }

  void
  record(ID3D12GraphicsCommandList *list, const D3D12_TEXTURE_COPY_LOCATION &dst, D3D12_TEXTURE_COPY_LOCATION src) const {
    if (!barriers)
      transition(list, dst.pResource, sampled, D3D12_RESOURCE_STATE_COPY_DEST);
    for (UINT y = 0; y < width; y += block)
      for (UINT x = 0; x < width; x += block) {
        src.PlacedFootprint.Offset = slot(x, y) * stride;
        if (barriers)
          transition(list, dst.pResource, sampled, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_BOX box{x, y, 0, x + block, y + block, 1};
        list->CopyTextureRegion(&dst, x, y, 0, &src, patterns ? nullptr : &box);
        if (barriers)
          transition(list, dst.pResource, D3D12_RESOURCE_STATE_COPY_DEST, sampled);
      }
    if (!barriers)
      transition(list, dst.pResource, D3D12_RESOURCE_STATE_COPY_DEST, sampled);
  }

  static UINT16
  value(UINT x, UINT y, UINT slot, UINT frame) {
    return UINT16(1 + (x * 13u + y * 31u + slot * 97u + frame * 251u) % 65533u);
  }

  int
  fill(ID3D12Resource *upload, UINT frame) const {
    UINT16 *mapped;
    CHECK(upload->Map(0, nullptr, (void **)&mapped));
    memset(mapped, 0, upload_size);
    for (UINT i = 0; i < (patterns ? patterns : 1); ++i)
      for (UINT y = 0; y < edge; ++y)
        for (UINT x = 0; x < edge; ++x)
          mapped[(i * stride + y * pitch) / 2 + x] = value(x, y, i, frame);
    upload->Unmap(0, nullptr);
    return 0;
  }

  int
  verify(ID3D12Resource *copy, UINT frame, UINT &bad) const {
    UINT16 *mapped;
    CHECK(copy->Map(0, nullptr, (void **)&mapped));
    for (UINT y = 0; y < width; ++y)
      for (UINT x = 0; x < width; ++x) {
        const UINT16 got = mapped[y * width + x], expected = value(x % edge, y % edge, slot(x, y), frame);
        if (got != expected && bad++ < 3)
          printf("mismatch %u,%u %04x instead of %04x\n", x, y, got, expected);
      }
    copy->Unmap(0, nullptr);
    return 0;
  }

  int run(UINT frames) const;
};

int
Grid::run(UINT frames) const {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  ComPtr<ID3D12Resource> target;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC tex{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, width, 1, 1, DXGI_FORMAT_R16_UINT, {1, 0},
                          D3D12_TEXTURE_LAYOUT_UNKNOWN};
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, sampled, nullptr, IID_PPV_ARGS(&target)));
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, upload_size, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto copy = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, image_size, D3D12_RESOURCE_STATE_COPY_DEST);
  auto stamps = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!upload || !copy || !stamps)
    return 3;
  D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
  ComPtr<ID3D12QueryHeap> queries;
  CHECK(device->CreateQueryHeap(&q, IID_PPV_ARGS(&queries)));
  UINT64 freq;
  CHECK(queue->GetTimestampFrequency(&freq));
  if (!freq)
    return 3;
  D3D12_TEXTURE_COPY_LOCATION dst{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  src.PlacedFootprint.Footprint = {tex.Format, edge, edge, 1, pitch};
  D3D12_TEXTURE_COPY_LOCATION out{copy.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  out.PlacedFootprint.Footprint = {tex.Format, width, width, 1, width * 2};
  printf("side=%u block=%u patterns=%u barriers=%u calls=%u bytes=%llu frequency=%llu\n", width, block, patterns,
         UINT(barriers), (width / block) * (width / block), image_size, freq);
  for (UINT frame = 0; frame < frames; ++frame) {
    if (fill(upload.Get(), frame))
      return 1;
    CHECK(forget(copy.Get()));
    CHECK(forget(stamps.Get()));
    const auto start = Clock::now();
    list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    record(list.Get(), dst, src);
    list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamps.Get(), 0);
    CHECK(list->Close());
    const auto close = Clock::now();
    CHECK(execute(device.Get(), queue.Get(), list.Get()));
    const auto finish = Clock::now();
    UINT64 *times;
    CHECK(stamps->Map(0, nullptr, (void **)&times));
    const auto first = times[0], last = times[1];
    stamps->Unmap(0, nullptr);
    if (first >= last || last == UINT64_MAX) {
      printf("invalid gpu stamps %llu -> %llu\n", first, last);
      return 4;
    }
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    transition(list.Get(), target.Get(), sampled, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyTextureRegion(&out, 0, 0, 0, &dst, nullptr);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, sampled);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    UINT bad = 0;
    if (verify(copy.Get(), frame, bad))
      return 1;
    printf("frame=%u record=%.4f submit_wait=%.4f total=%.4f gpu=%.4f wrong=%u pixels=%u\n", frame,
           elapsed(start, close), elapsed(close, finish), elapsed(start, finish), (last - first) * 1000.0 / freq, bad,
           width * width);
    fflush(stdout);
    if (bad)
      return 5;
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
  }
  CHECK(list->Close());
  printf("passed: %u frames checked in full\n", frames);
  return 0;
}

int
main(int argc, char **argv) {
  UINT width, block, patterns, barriers, frames;
  auto number = [](std::string_view text, UINT &out) {
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, out);
    return result.ec == std::errc{} && result.ptr == end;
  };
  // cap a submission at the 512 by 512 tiles of the largest case.
  if (argc != 6 || !number(argv[1], width) || !number(argv[2], block) || !number(argv[3], patterns) ||
      !number(argv[4], barriers) || !number(argv[5], frames) || !width || width > 8192 || !block || width % block ||
      width * sizeof(UINT16) % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT || patterns > 256 || barriers > 1 || !frames ||
      frames > 100 || width / block > 512) {
    printf("usage: d3d12_texture_upload side tile patterns barriers frames\n");
    return 2;
  }
  const Grid grid{width, block, patterns, barriers != 0};
  if (grid.upload_size > 256u * 1024 * 1024)
    return 2;
  return grid.run(frames);
}
