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

#pragma once

#include "mullion_texture.hpp"
#include "mullion_scaler.hpp"
#include "mullion_command_constants.hpp"
#include <algorithm>
#include <cstdint>
#include "mullion_context.hpp"

namespace mullion {

// a run of PipelineStatisticsResult in one GPU heap buffer: `used` of `capacity` are the pass's draws'. A pass starts
// with a small block and each next one doubles up to kCapacity, so a pass of a few draws does not take 56 KB of the
// recording arena (a list of hundreds of passes would not fit)
struct StatisticsBlock {
  static constexpr uint32_t kFirstCapacity = 16;
  static constexpr uint32_t kCapacity = 1024;
  obj_handle_t buffer;
  uint64_t offset, address;
  uint32_t used, capacity;
  StatisticsBlock *next;
};

// bindings recorded once; the queue submits each part before making the next
struct ComputePartsEncoderData : ComputeEncoderData {
  WMTSize size;
  const D3D12_DISPATCH_ARGUMENTS *indirect = nullptr;
  uint64_t at_once;
};
struct AccelerationStructure;
struct AccelerationStructureInputs;

// a build or a copy fills a structure when the queue gets to it: its inputs are then `kept`, or those `from` has
struct AccelerationStructureFilled {
  AccelerationStructure *structure;
  AccelerationStructureInputs *kept;
  AccelerationStructure *from;
  AccelerationStructureFilled *next;
};
struct AccelerationStructureEncoderData : EncoderData {
  wmtcmd_accelerationstructure_nop cmd_head;
  wmtcmd_base *cmd_tail;
  // in the order of the pass's commands
  AccelerationStructureFilled *filled, **filled_tail;
};

// the passes up to `end` are left out when the predication region's kernel wrote that it skips
struct PredicateEncoderData : EncoderData {
  const uint32_t *skips;
  EncoderData *end;
};

// MetalFX temporal upscaling (`temporal`), temporal denoised upscaling (`denoised`, its inputs in `denoise`), or frame
// interpolation (`interpolator`, its inputs in `interpolate`). `spatial` scales `color` to `output` alone: a frame's
// upscale while its temporal scaler is being made ready
struct UpscaleEncoderData : EncoderData {
  Rc<TemporalScaler> temporal;
  Rc<SpatialScaler> spatial;
  Rc<DenoisedScaler> denoised;
  Rc<FrameInterpolator> interpolator;
  WMT::Texture color, output, depth, motion, exposure, reactive;
  WMT::Reference<WMT::Texture> converted_depth, converted_motion;
  // the inputs copied into textures of the scaler's size (FitUpscaleInput): color, depth, motion, reactive
  std::array<WMT::Reference<WMT::Texture>, 4> fitted;
  // the part of `color` that `spatial` scales, from its corner; 0: all of it
  uint32_t content_width = 0, content_height = 0;
  WMTFXTemporalScalerProps props;
  WMTFXDenoisedScaleArgs denoise;
  WMTFXFrameInterpolateArgs interpolate;
};

// a command on acceleration structures that cannot be recorded when the application records it: a deserializing
// copy, whose source is in memory only once the work before has run, or a command on a structure that such a copy
// makes. the queue records it when it gets there, on a list of its own
struct LaterEncoderData : EncoderData {
  uint64_t serial, barrier;
  enum { Copy, Information, Build } command;
  // CopyRaytracingAccelerationStructure
  D3D12_GPU_VIRTUAL_ADDRESS destination, source;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode;
  // EmitRaytracingAccelerationStructurePostbuildInfo, and BuildRaytracingAccelerationStructure's information
  const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *information;
  UINT information_count;
  const D3D12_GPU_VIRTUAL_ADDRESS *sources;
  UINT source_count;
  // BuildRaytracingAccelerationStructure, its geometries in an array
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build;

  // an export reads the CPU's inputs but changes none. a fresh mesh reads no earlier structure.
  bool
  Independent() const {
    switch (command) {
    case Copy:
      return mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE ||
             mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_VISUALIZATION_DECODE_FOR_TOOLS;
    case Build:
      return build.Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL &&
             !(build.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) &&
             !information_count;
    case Information:
      return false;
    }
  }

  void
  Record(ID3D12GraphicsCommandList4 *list) const {
    switch (command) {
    case Copy:
      list->CopyRaytracingAccelerationStructure(destination, source, mode);
      break;
    case Build:
      list->BuildRaytracingAccelerationStructure(&build, information_count, information);
      break;
    case Information:
      list->EmitRaytracingAccelerationStructurePostbuildInfo(information, source_count, sources);
      break;
    }
  }
};

// timestamp queries' samples, copied to a buffer: Metal makes them readable only once their command buffer completes.
// a readback heap's buffer is one the GPU never reads, so the CPU writes it then, through `readback` at its memory
struct ResolveTimestampsData : EncoderData {
  MTLD3D12QueryHeap *heap;
  ID3D12Resource *readback = nullptr;
  void *memory = nullptr;
  uint32_t start;
  uint32_t count;
  WMT::Buffer dst;
  uint64_t dst_offset;
};

}; // namespace mullion
