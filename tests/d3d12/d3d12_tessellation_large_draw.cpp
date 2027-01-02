// contract: a tessellated draw records and draws whatever its hull shader outputs, as a list holds any number of
// draws. one draw of 4096 patches in 80 instances, each patch 32 control points of 8 registers, has 1.25 GB of hull
// outputs, past the 1 GB a device records its lists' GPU data into: where a draw kept them there, its list would not
// close. each patch covers the whole target at factor 1 and the pixel shader adds 1 (blend one + one) from values the
// last control point carries, plus its SV_InstanceID, which counts from 0 whatever the draw's first instance ("the
// instance ID of the current instance, starting from 0"), so every pixel reads the patches and their instances once
// each: drawn directly and indexed, from instance 5
#include "d3d12_patch_target.hpp"

int
main(int argc, char **argv) {
  // Metal frees a command buffer's mesh memory some time after it has completed (measured on an M1 Pro: a pause of
  // 1 s or more between two such draws avoids it, 0.5 s or less does not), and the two draws together hold more than
  // 4 GB, so each runs in its own process
  const std::string mode = argc > 2 ? argv[2] : "direct";
  const bool indexed = mode == "indexed" || mode == "indexed-indirect";
  const bool indirect = mode == "indirect" || mode == "indexed-indirect";
  if (mode != "direct" && !indexed && !indirect) {
    printf("failed: invalid draw mode %s\n", mode.c_str());
    return 1;
  }
  step("drawn %s", mode.c_str());
  PatchTarget pixels;
  if (int status = pixels.create(argc, argv, patches::payload_shader))
    return status;
  auto device = pixels.device.Get();

  constexpr auto input = patches::payload;
  constexpr UINT vertices = input.vertices();
  auto indices = buffer(device, D3D12_HEAP_TYPE_UPLOAD, vertices * sizeof(UINT), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!indices) {
    printf("failed: buffers not created\n");
    return 1;
  }
  UINT *index;
  CHECK(indices->Map(0, nullptr, (void **)&index));
  for (UINT i = 0; i < vertices; i++)
    index[i] = i;
  indices->Unmap(0, nullptr);

  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(
      device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, pixels.allocator.Get(), nullptr, IID_PPV_ARGS(&list))
  );
  CHECK(list->Close());
  CHECK(pixels.allocator->Reset());
  CHECK(list->Reset(pixels.allocator.Get(), pixels.pso.Get()));
  pixels.bind(list.Get(), D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST);
  IndirectPatches commands;
  if (indexed) {
    D3D12_INDEX_BUFFER_VIEW view{indices->GetGPUVirtualAddress(), vertices * UINT(sizeof(UINT)), DXGI_FORMAT_R32_UINT};
    list->IASetIndexBuffer(&view);
    if (indirect) {
      CHECK(commands.record(
          device, list.Get(), D3D12_DRAW_INDEXED_ARGUMENTS{vertices, input.instances, 0, 0, input.first}, input.points
      ));
    } else {
      list->DrawIndexedInstanced(vertices, input.instances, 0, 0, input.first);
    }
  } else if (indirect) {
    CHECK(commands.record(
        device, list.Get(), D3D12_DRAW_ARGUMENTS{vertices, input.instances, 0, input.first}, input.points
    ));
  } else {
    list->DrawInstanced(vertices, input.instances, 0, input.first);
  }
  pixels.copy(list.Get());
  transition(list.Get(), pixels.target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  return pixels.check(list.Get(), input.expected);
}
