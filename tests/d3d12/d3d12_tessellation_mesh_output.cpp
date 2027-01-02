// contract: a tessellated draw draws every patch whatever its domain shader puts out, as Direct3D 12 has no limit on
// the vertices of a draw. one draw of 64 patches in 40 instances, each patch 4 control points of one register, has
// small hull outputs, while at factor 64 each patch is 65 mesh threadgroups of vertices with a position and 8 more
// registers: past the payload and mesh geometry Apple7 and Apple8 give one mesh draw, where an M1 Pro drew 2505 of
// the 2560 patches and no error when only the payload counted. each patch covers the whole target and the pixel
// shader adds 1 (blend one + one) from values its vertices carry, so every pixel reads each patch and instance once
#include "d3d12_patch_target.hpp"

int
main(int argc, char **argv) {
  // the wide variant submits the same patches in one instance, too large to split by instance
  const std::string mode = argc > 2 ? argv[2] : "direct";
  const bool wide = mode == "wide" || mode == "wide-indirect";
  const bool indirect = mode == "indirect" || mode == "wide-indirect";
  if (mode != "direct" && !wide && !indirect) {
    printf("failed: invalid draw mode %s\n", mode.c_str());
    return 1;
  }
  const auto input = wide ? patches::wide : patches::output;
  PatchTarget pixels;
  if (int status = pixels.create(argc, argv, patches::output_shader))
    return status;
  auto device = pixels.device.Get();

  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(
      0, D3D12_COMMAND_LIST_TYPE_DIRECT, pixels.allocator.Get(), pixels.pso.Get(), IID_PPV_ARGS(&list)
  ));

  pixels.bind(list.Get(), D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
  IndirectPatches commands;
  if (indirect) {
    CHECK(commands.record(
        device, list.Get(), D3D12_DRAW_ARGUMENTS{input.vertices(), input.instances, 0, input.first}, input.points
    ));
  } else {
    list->DrawInstanced(input.vertices(), input.instances, 0, input.first);
  }
  pixels.copy(list.Get());
  return pixels.check(list.Get(), input.expected);
}
