// contract: tiled resources, tier 4 (D3D12TiledResourceTier4): a reserved Texture2D array may contain packed mips.
// GetResourceTiling numbers every slice's standard mips first and places all slices' packed tails after them
// (vkd3d-proton test_get_resource_tiling: 512x512 RGBA8, 4 slices, 10 mips -> 84 standard tiles, tail from tile 84,
// 88 tiles total). maps the last standard mip and packed tail of every slice to distinct heap tiles, copies distinct
// bytes into each subresource, and copies them back to verify each slice's standard mip and packed tail are independent.
#include "d3d12_test.hpp"
#include <algorithm>
#include <vector>

int
main() {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
  if (options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER(4)) {
    printf("skipped: tiled resources tier %u\n", options.TiledResourcesTier);
    return 77;
  }

  constexpr UINT kSide = 512, kSlices = 4;
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, kSide, kSide, kSlices, 0, DXGI_FORMAT_R8G8B8A8_UNORM,
                           {1, 0}, D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE};
  ComPtr<ID3D12Resource> texture;
  CHECK(device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)));
  desc = texture->GetDesc();
  const UINT mips = desc.MipLevels, subresources = mips * kSlices;

  UINT total = 0, tiling_count = subresources;
  D3D12_PACKED_MIP_INFO packed{};
  D3D12_TILE_SHAPE shape{};
  std::vector<D3D12_SUBRESOURCE_TILING> tilings(subresources);
  device->GetResourceTiling(texture.Get(), &total, &packed, &shape, &tiling_count, 0, tilings.data());
  if (!expect(mips == 10 && tiling_count == 40, "mips %u, tiling count %u, want 10 and 40", mips, tiling_count))
    return verdict();
  expect(shape.WidthInTexels == 128 && shape.HeightInTexels == 128 && shape.DepthInTexels == 1,
         "tile shape %ux%ux%u, want 128x128x1", shape.WidthInTexels, shape.HeightInTexels, shape.DepthInTexels);
  if (!expect(packed.NumStandardMips >= 3 && packed.NumPackedMips == mips - packed.NumStandardMips &&
                  packed.NumPackedMips > 0 && packed.NumTilesForPackedMips > 0,
              "packed mips: %u standard, %u packed in %u tiles (of %u mips)", packed.NumStandardMips,
              packed.NumPackedMips, packed.NumTilesForPackedMips, mips))
    return verdict();

  UINT standard_tiles = 0;
  for (UINT slice = 0; slice < kSlices; slice++)
    for (UINT mip = 0; mip < mips; mip++) {
      UINT sub = slice * mips + mip;
      const auto &t = tilings[sub];
      if (mip < packed.NumStandardMips) {
        UINT w = (std::max(kSide >> mip, 1u) + shape.WidthInTexels - 1) / shape.WidthInTexels;
        UINT h = (std::max(kSide >> mip, 1u) + shape.HeightInTexels - 1) / shape.HeightInTexels;
        expect(t.WidthInTiles == w && t.HeightInTiles == h && t.DepthInTiles == 1,
               "slice %u mip %u tiles %ux%ux%u, want %ux%ux1", slice, mip, t.WidthInTiles, t.HeightInTiles,
               t.DepthInTiles, w, h);
        expect(t.StartTileIndexInOverallResource == standard_tiles, "slice %u mip %u start tile %u, want %u", slice,
               mip, t.StartTileIndexInOverallResource, standard_tiles);
        standard_tiles += t.WidthInTiles * t.HeightInTiles * t.DepthInTiles;
      } else {
        expect(!t.WidthInTiles && !t.HeightInTiles && !t.DepthInTiles &&
                   t.StartTileIndexInOverallResource == D3D12_PACKED_TILE,
               "slice %u mip %u packed tiling (%u,%u,%u) start %u, want (0,0,0) D3D12_PACKED_TILE", slice, mip,
               t.WidthInTiles, t.HeightInTiles, t.DepthInTiles, t.StartTileIndexInOverallResource);
      }
    }
  expect(packed.StartTileIndexInOverallResource == standard_tiles, "packed tail start %u, want %u",
         packed.StartTileIndexInOverallResource, standard_tiles);
  expect(total == standard_tiles + packed.NumTilesForPackedMips && total >= 88,
         "total tiles %u (standard %u + packed %u), want >= 88", total, standard_tiles, packed.NumTilesForPackedMips);
  if (packed.NumStandardMips == 3) {
    expect(standard_tiles == 84, "standard tiles %u, want 84", standard_tiles);
    expect(packed.StartTileIndexInOverallResource == 84, "packed tail start %u, want 84",
           packed.StartTileIndexInOverallResource);
  }

  const UINT last_std = packed.NumStandardMips - 1;
  const UINT last_std_tiles = tilings[last_std].WidthInTiles * tilings[last_std].HeightInTiles;
  const UINT total_mapped = kSlices * last_std_tiles + packed.NumTilesForPackedMips;

  ComPtr<ID3D12Heap> heap;
  D3D12_HEAP_DESC heap_desc{UINT64(total_mapped) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES,
                            {D3D12_HEAP_TYPE_DEFAULT},
                            0,
                            D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES};
  CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  for (UINT slice = 0; slice < kSlices; slice++) {
    D3D12_TILED_RESOURCE_COORDINATE origin{0, 0, 0, slice * mips + last_std};
    D3D12_TILE_REGION_SIZE region{last_std_tiles};
    UINT offset = slice * last_std_tiles, count = last_std_tiles;
    queue->UpdateTileMappings(texture.Get(), 1, &origin, &region, heap.Get(), 1, nullptr, &offset, &count,
                              D3D12_TILE_MAPPING_FLAG_NONE);
  }
  {
    D3D12_TILED_RESOURCE_COORDINATE origin{0, 0, 0, packed.NumStandardMips};
    D3D12_TILE_REGION_SIZE region{packed.NumTilesForPackedMips};
    UINT offset = kSlices * last_std_tiles, count = packed.NumTilesForPackedMips;
    queue->UpdateTileMappings(texture.Get(), 1, &origin, &region, heap.Get(), 1, nullptr, &offset, &count,
                              D3D12_TILE_MAPPING_FLAG_NONE);
  }

  std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(subresources);
  std::vector<UINT> rows(subresources);
  std::vector<UINT64> row_bytes(subresources);
  UINT64 bytes = 0;
  device->GetCopyableFootprints(&desc, 0, subresources, 0, footprints.data(), rows.data(), row_bytes.data(), &bytes);
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && readback, "staging buffers were not made"))
    return verdict();
  CHECK(forget(readback.Get()));

  auto value = [](UINT slice, UINT mip, UINT row, UINT64 col) {
    return (unsigned char)((slice + 1) * 0x25 + (mip + 1) * 0x07 + row * 3 + col);
  };
  unsigned char *in, *out;
  CHECK(upload->Map(0, nullptr, (void **)&in));
  for (UINT slice = 0; slice < kSlices; slice++)
    for (UINT mip = last_std; mip < mips; mip++) {
      UINT sub = slice * mips + mip;
      for (UINT row = 0; row < rows[sub]; row++)
        for (UINT64 col = 0; col < row_bytes[sub]; col++)
          in[footprints[sub].Offset + row * footprints[sub].Footprint.RowPitch + col] = value(slice, mip, row, col);
      D3D12_TEXTURE_COPY_LOCATION to{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      to.SubresourceIndex = sub;
      D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      from.PlacedFootprint = footprints[sub];
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
  upload->Unmap(0, nullptr);

  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (UINT slice = 0; slice < kSlices; slice++)
    for (UINT mip = last_std; mip < mips; mip++) {
      UINT sub = slice * mips + mip;
      D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      to.PlacedFootprint = footprints[sub];
      D3D12_TEXTURE_COPY_LOCATION from{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      from.SubresourceIndex = sub;
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  CHECK(readback->Map(0, nullptr, (void **)&out));
  for (UINT slice = 0; slice < kSlices; slice++)
    for (UINT mip = last_std; mip < mips; mip++) {
      UINT sub = slice * mips + mip;
      UINT64 wrong = 0;
      unsigned char got_first = 0, want_first = 0;
      for (UINT row = 0; row < rows[sub]; row++)
        for (UINT64 col = 0; col < row_bytes[sub]; col++) {
          auto got = out[footprints[sub].Offset + row * footprints[sub].Footprint.RowPitch + col];
          auto want = value(slice, mip, row, col);
          if (got != want && !wrong++)
            got_first = got, want_first = want;
        }
      expect(wrong == 0, "slice %u mip %u: %llu wrong bytes, first %#x, want %#x", slice, mip,
             (unsigned long long)wrong, got_first, want_first);
    }
  readback->Unmap(0, nullptr);
  return verdict();
}
