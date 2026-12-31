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

#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "mullion_diag.hpp"
#include "d3d12_pageable.hpp"
#include "d3d12_command_allocator.hpp"

namespace mullion {

constexpr auto kSharedHeader = R"(
#include <metal_stdlib>

using namespace metal;

// IndirectGroups
struct mullion_indirect_groups {
  packed_uint3 workers, groups;
};

struct mullion_compute_command_data {
  command_buffer cmd_buf;
  ulong max_count;
  device uint * max_count_buffer;
  device char * argument_buffer;
  device ulong * static_samplers;
  device ulong * rootsig_qwords;
  uint rootsig_qwords_stride;
  packed_uint3 tgsize;
  device char * rays;
  uint ray_flags;
  uint groups_at_once;
  device ulong *statistics;
  packed_uint2 execution_range;
  device mullion_indirect_groups * dispatches;
  device ulong * rootsig_base;
};

struct d3d12_draw_arguments {
  uint vertex_count_per_instance;
  uint instance_count;
  uint start_vertex_location;
  uint start_instance_location;
};

struct d3d12_draw_indexed_arguments {
  uint index_count_per_instance;
  uint instance_count;
  uint start_index_location;
  int base_vertex_location;
  uint start_instance_location;
};

struct d3d12_vertex_buffer_view {
  device void * buffer;
  uint size_in_bytes;
  uint stride_in_bytes;
};

struct d3d12_index_buffer_view {
  device void * buffer;
  uint size_in_bytes;
  uint format;
};

// IndirectMeshDraw
struct mullion_indirect_mesh_draw {
  d3d12_index_buffer_view view;
  uint control_points;
  uint padding[3];
  uint arguments[5];
  packed_uint3 threadgroups;
  uint zero[4];
};

struct mullion_vertex_buffer {
  device void * buffer;
  uint stride;
  uint length;
};

struct mullion_draw_statistics {
  ulong pixels, primitives, vertices, shaders[4];
};

struct mullion_fragment_inputs {
  uint2 bounds;
  device uchar *samples;
  uint rate, combiners[2], width, height;
  device uchar *image;
};

inline void bind_fragment_inputs(thread render_command &command, device mullion_fragment_inputs *inputs,
                                 uint bounds, uint samples, uint rate, uint image) {
  if (!inputs)
    return;
  if (inputs->samples) {
    command.set_fragment_buffer(&inputs->bounds, bounds);
    command.set_fragment_buffer(inputs->samples, samples);
  }
  if (inputs->image) {
    command.set_fragment_buffer(&inputs->rate, rate);
    command.set_fragment_buffer(inputs->image, image);
  }
}

struct mullion_render_command_data {
  command_buffer cmd_buf;
  ulong max_count;
  device uint * max_count_buffer;
  device char * argument_buffer;
  device ulong * static_samplers;
  device ulong * rootsig_qwords;
  uint rootsig_qwords_stride;
  uint primitive_type;
  device char * vertex_buffer;
  d3d12_index_buffer_view view, native;
  uint vertex_argbuf_stride;
  uint control_points;
  uint threads_per_patch;
  uint tessellation_parts;
  uint geometry_threads;
  uint geometry_increment;
  uint geometry_max_warps;
  packed_uint3 object_threads;
  packed_uint3 mesh_threads;
  uint vertex_slots;
  uint bind_vertex_base;
  device uint * most;
  device uint * omitted;
  device mullion_indirect_mesh_draw * draws;
  device mullion_draw_statistics *pixel_statistics;
  device float *depth_ranges, *raster_scale;
  device uint *view_instance;
  device mullion_fragment_inputs *fragment_inputs;
  device mullion_draw_statistics *statistics;
  device uint *so_targets;
  ulong so_scratch_size;
  uint so_invocations, so_workloads;
  device uint *so_lacked;
  uint statistics_first, statistics_step, statistics_cut, statistics_cuts;
  device ulong * rootsig_base;
  device mullion_vertex_buffer * vertex_base;
  packed_uint2 execution_range;
};

)";
// mullion_draw_statistics, whose last four counts the geometry shader's threads add to
static_assert(sizeof(PipelineStatisticsResult) == (3 + 4) * sizeof(uint64_t));

class MTLD3D12CommandSignatureImpl : public MTLD3D12Pageable<MTLD3D12CommandSignature> {
  WMT::Reference<WMT::Library> statistics_library_;
  Resident<WMT::ComputePipelineState> statistics_resolver_;
  mullion::mutex statistics_mutex_;

public:
  MTLD3D12CommandSignatureImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12CommandSignature>(pDevice) {}

  WMT::ComputePipelineState StatisticsResolver() override {
    std::lock_guard lock(statistics_mutex_);
    if (!statistics_resolver_) {
      WMT::Reference<WMT::Error> error;
      auto function = statistics_library_.newFunction("count_indirect_strips");
      statistics_resolver_ = device_->GetMTLDevice().newComputePipelineState(function, error);
      if (!statistics_resolver_) {
        ERR("Failed to create indirect statistics pipeline: ", error.description().getUTF8String());
        abort();
      }
    }
    return statistics_resolver_;
  }

  HRESULT
  Initialize(const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature) {
    Com<ID3D12VersionedRootSignatureDeserializer> deserializer;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *root_desc = nullptr;
    if (pRootSignature) {
      const void *blob;
      auto size = static_cast<MTLD3D12RootSignature *>(pRootSignature)->GetBlob(&blob);
      HRESULT hr = D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&deserializer));
      if (FAILED(hr))
        return hr;
      deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &root_desc);
    }
    std::stringstream source;
    D3D12_INDIRECT_ARGUMENT_TYPE side_effect = ~(D3D12_INDIRECT_ARGUMENT_TYPE){};
    UpdateRootArguments = false;
    UpdateVertexBuffers = false;
    uint32_t ib_index = ~-0u;
    UINT bytes = 0;
    UINT next_root = 0, next_constant = 0;

    source << kSharedHeader;

    source << "struct __attribute__ ((packed)) d3d12_arguments {\n";

    for (unsigned i = 0; i < pDesc->NumArgumentDescs; i++) {
      if (~side_effect != 0u)
        return FAIL(E_INVALIDARG);
      auto &arg = pDesc->pArgumentDescs[i];
      std::optional<D3D12_ROOT_PARAMETER_TYPE> parameter_type;
      switch (arg.Type) {
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        break;
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        parameter_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
        break;
      case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        parameter_type = D3D12_ROOT_PARAMETER_TYPE_SRV;
        break;
      case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
        break;
      default:
        break;
      }
      // DirectX-Specs, Indirect Drawing, Validation: root slots and constant ranges are ordered and compatible.
      if (parameter_type) {
        UINT index = arg.Constant.RootParameterIndex;
        if (!root_desc || index >= root_desc->Desc_1_1.NumParameters || index < next_root)
          return FAIL(E_INVALIDARG);
        auto &parameter = root_desc->Desc_1_1.pParameters[index];
        if (parameter.ParameterType != *parameter_type)
          return FAIL(E_INVALIDARG);
        if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT) {
          auto &constant = arg.Constant;
          auto end = uint64_t(constant.DestOffsetIn32BitValues) + constant.Num32BitValuesToSet;
          if (!constant.Num32BitValuesToSet ||
              (index == next_root && constant.DestOffsetIn32BitValues < next_constant) ||
              end > parameter.Constants.Num32BitValues)
            return FAIL(E_INVALIDARG);
          next_root = index;
          next_constant = constant.DestOffsetIn32BitValues + constant.Num32BitValuesToSet;
        } else {
          next_root = index + 1;
          next_constant = 0;
        }
      }
      switch (arg.Type) {
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: {
        bytes += sizeof(D3D12_DISPATCH_ARGUMENTS);
        side_effect = arg.Type;
        source << "packed_uint3 dispatch;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: {
        bytes += sizeof(D3D12_DRAW_ARGUMENTS);
        side_effect = arg.Type;
        source << "d3d12_draw_arguments draw;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: {
        bytes += sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        side_effect = arg.Type;
        source << "d3d12_draw_indexed_arguments draw_indexed;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: {
        auto slot = arg.VertexBuffer.Slot;
        if (slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT || (ResetVertexBuffers & (1u << slot)))
          return FAIL(E_INVALIDARG);
        ResetVertexBuffers |= 1u << slot;
        bytes += sizeof(D3D12_VERTEX_BUFFER_VIEW);
        UpdateVertexBuffers = true;
        source << "d3d12_vertex_buffer_view vb_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: {
        bytes += sizeof(D3D12_INDEX_BUFFER_VIEW);
        if (ib_index != ~0u)
          return FAIL(E_INVALIDARG);
        ib_index = i;
        source << "d3d12_index_buffer_view ib;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: {
        bytes += arg.Constant.Num32BitValuesToSet * sizeof(UINT);
        UpdateRootArguments = true;
        for (unsigned j = 0; j < arg.Constant.Num32BitValuesToSet; j++) {
          source << "uint constant_" << i << "_" << j << ";\n";
        }
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: {
        bytes += sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
        UpdateRootArguments = true;
        source << "ulong cb_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: {
        bytes += sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
        UpdateRootArguments = true;
        source << "ulong srv_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
        bytes += sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
        UpdateRootArguments = true;
        source << "ulong uav_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: {
        bytes += sizeof(D3D12_DISPATCH_MESH_ARGUMENTS);
        side_effect = arg.Type;
        source << "packed_uint3 dispatch_mesh;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: {
        bytes += sizeof(D3D12_DISPATCH_RAYS_DESC);
        side_effect = arg.Type;
        // D3D12_DISPATCH_RAYS_DESC
        source << "ulong ray_generation_record, ray_generation_size, miss_table, miss_size, miss_stride, hit_group_table, "
                  "hit_group_size, hit_group_stride, callable_table, callable_size, callable_stride;\n"
                  "packed_uint3 ray_dimensions;\n";
        break;
      }
      default:
        return FAIL(E_INVALIDARG);
      }
    }
    source << "};\n\n";

    // DirectX-Specs "Indirect Drawing": an index buffer goes with an indexed draw, the stride is a multiple of four
    // that holds the arguments, and a root signature is given if and only if an argument changes a root argument
    if (~side_effect == 0 || (ib_index != ~0u && side_effect != D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) ||
        pDesc->ByteStride % sizeof(UINT) || pDesc->ByteStride < bytes || UpdateRootArguments != !!pRootSignature)
      return FAIL(E_INVALIDARG);
    // ray dispatches are no commands of an indirect command buffer: the resolver leaves an IndirectRays for each,
    // which ExecuteIndirect dispatches the pipeline's kernel with
    bool rays = side_effect == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
    bool is_compute = rays || side_effect == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    if (is_compute && UpdateVertexBuffers)
      return FAIL(E_INVALIDARG);
    bool indexed = side_effect == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    // a tessellated draw runs each group of patches in one object threadgroup of 32 threads (airconv's layout), a
    // geometry pipeline's its vertices likewise. for those the resolver leaves an IndirectMeshDraw (command_data.draws):
    // what the command's object stage reads and the draw's threadgroups, none for a command that draws nothing. an
    // ordinary pipeline's draw follows as the else branch
    auto tessellate = [&](const char *args, const char *count, const char *view, size_t words) {
      source << "if (command_data.draws) {\n";
      source << "device mullion_indirect_mesh_draw &draw = command_data.draws[i];\n";
      source << "draw.view = *(" << view << ");\n";
      source << "draw.control_points = command_data.control_points;\n";
      source << "for (uint word = 0; word < " << words << "; word++)\n";
      source << "draw.arguments[word] = reinterpret_cast<device uint *>(&arg." << args << ")[word];\n";
      source << "uint patches = command_data.threads_per_patch ? arg." << args << "." << count
             << " / command_data.control_points : 0, per_group = 32 / max(command_data.threads_per_patch, 1u);\n";
      source << "uint3 grid = uint3(0);\n";
      source << "if (arg." << args << "." << count << " && arg." << args << ".instance_count)\n";
      source << "grid = command_data.geometry_threads ? uint3((arg." << args << "." << count
             << " - 1) / command_data.geometry_increment + 1, arg." << args << ".instance_count, 1) : "
             << "uint3(patches / per_group + (patches % per_group != 0), arg." << args
             << ".instance_count, patches ? command_data.tessellation_parts : 0);\n";
      // a geometry command over the mesh threadgroups a draw may start draws nothing
      source << "ulong object_groups = ulong(grid.x) * grid.y;\n";
      source << "if (command_data.omitted && object_groups > command_data.geometry_max_warps) {\n";
      source << "command_data.omitted[i] = uint(min(object_groups, ulong(UINT_MAX)));\n";
      source << "grid = uint3(0);\n";
      source << "}\n";
      // stream output's grid, when the command's scratch (SM50StreamOutputScratch) fits, and the words of it its
      // passes add to (SM50StreamOutputZeroed): the filled sizes, then per stream a word for each object threadgroup
      // and each block of them, and after a tessellator one for each workload an object threadgroup may have
      // (SM50StreamOutputTessellationScratch). a command whose scratch does not fit is left out, with what it needed
      constexpr uint32_t block = 1u << SM50_STREAM_OUTPUT_BLOCK_SHIFT;
      uint64_t start = SM50StreamOutputZeroed(0), per_total = (SM50StreamOutputZeroed(block) - start) / (block + 1),
               per_count = SM50StreamOutputScratch(1, 1) - SM50StreamOutputScratch(1, 0);
      source << "if (command_data.so_targets) {\n";
      source << "ulong groups = ulong(grid.x) * grid.y;\n";
      source << "ulong zeroed = groups ? " << start << " + " << per_total << " * (groups + ((groups + " << block - 1
             << ") >> " << SM50_STREAM_OUTPUT_BLOCK_SHIFT << ") + groups * command_data.so_workloads) : 0;\n";
      source << "ulong need = zeroed + " << per_count
             << " * groups * max(command_data.so_workloads, 1u) * command_data.so_invocations;\n";
      source << "if (need > command_data.so_scratch_size) {\n";
      source << "command_data.so_lacked[i] = uint(min(need, ulong(UINT_MAX)));\n";
      source << "grid = uint3(0);\n";
      source << "zeroed = 0;\n";
      source << "}\n";
      source << "device uint *targets = command_data.so_targets + i * " << sizeof(SM50_STREAM_OUTPUT_TARGETS) / 4 << ";\n";
      source << "targets[" << offsetof(SM50_STREAM_OUTPUT_TARGETS, warps) / 4 << "] = grid.x;\n";
      source << "targets[" << offsetof(SM50_STREAM_OUTPUT_TARGETS, instances) / 4 << "] = grid.y;\n";
      source << "draw.zero[0] = uint(zeroed / 4);\n";
      source << "draw.zero[1] = 1;\n";
      source << "}\n";
      source << "draw.threadgroups = grid.z > 1 ? grid.zxy : grid;\n";
      source << "} else\n";
    };
    // MULLION_D3D12_GPU_ERRORS: the largest numbers the commands ask for, which the report of a failed command buffer
    // gives with the pass: instances, vertices or indices, their start, the base vertex as written, start instance
    auto most = [&](const char *args, const char *count, const char *start, const char *base) {
      if (!diag::errors)
        return;
      const char *of[] = {"instance_count", count, start, base, "start_instance_location"};
      for (unsigned word = 0; word < std::size(of); word++)
        source << "atomic_fetch_max_explicit(reinterpret_cast<device atomic_uint *>(command_data.most) + " << word
               << ", uint(arg." << args << "." << of[word] << "), memory_order_relaxed);\n";
      source << "if (i == 0) command_data.most[" << std::size(of) << "] = count;\n";
    };
    CommandType = side_effect;
    ByteStride = pDesc->ByteStride;
    UpdateIndexBuffer = ib_index != ~0u;

    source << "[[kernel]] void resolve_indirect_commands([[thread_position_in_grid]] uint x, device "
             << (is_compute ? "mullion_compute_command_data" : "mullion_render_command_data")
             << " &command_data [[buffer(30)]]) {\n";
    // each thread resolves one command
    source << "ulong i = x;\n";
    source << "uint count = command_data.max_count_buffer ? "
              "command_data.max_count_buffer[0] : command_data.max_count;\n";
    if (!rays)
      source << "if (i == 0) command_data.execution_range = uint2(0, min(count, uint(command_data.max_count)));\n";
    source << "if (i >= command_data.max_count) return;\n";
    if (is_compute && !rays)
      source << "if (command_data.statistics) command_data.statistics[i] = 0;\n";
    if (!is_compute)
      source << "if (command_data.statistics && !command_data.statistics_cuts) {\n"
                "command_data.statistics[i] = {};\n"
                "if (!i) *command_data.pixel_statistics = {};\n"
                "}\n";
    if (!rays)
      source << "if (i >= count && !command_data." << (is_compute ? "dispatches" : "draws") << ") return;\n";
    source << "{\n";
    source << "device d3d12_arguments& arg = reinterpret_cast<device d3d12_arguments *>("
              "command_data.argument_buffer + i * "
           << pDesc->ByteStride << ")[0];\n";
    if (rays) {
      source << "device char *ray = command_data.rays + i * " << sizeof(IndirectRays) << ";\n";
      source << "device packed_uint3 &threadgroups = *reinterpret_cast<device packed_uint3 *>(ray + "
             << offsetof(IndirectRays, threadgroups) << ");\n";
      source << "threadgroups = uint3(0);\n";
    } else if (is_compute) {
      source << "if (command_data.dispatches) command_data.dispatches[i].workers = uint3(0);\n"
                "else { compute_command cmd(command_data.cmd_buf, i); cmd.reset(); }\n";
    } else {
      source << "render_command cmd(command_data.cmd_buf, i);\n"
                "if (command_data.draws) command_data.draws[i].threadgroups = uint3(0), command_data.draws[i].zero[0] = 0;\n"
                "else cmd.reset();\n";
      source << "if (command_data.omitted) command_data.omitted[i] = 0;\n";
      source << "if (command_data.so_lacked) command_data.so_lacked[i] = 0;\n";
    }
    source << "if (i >= count) return;\n";
    source << "device ulong * rootsig_qwords = command_data.rootsig_qwords + "
              "(i * command_data.rootsig_qwords_stride);\n";
    if (!is_compute)
      source << "device mullion_vertex_buffer * vertex_buffer = "
                "reinterpret_cast<device mullion_vertex_buffer *>(command_data.vertex_buffer + "
                "(i * command_data.vertex_argbuf_stride));\n";

    // a command that runs starts from the list's root arguments and vertex buffers, where it has its own to change:
    // the commands past the count get none, and are not run
    if (UpdateRootArguments)
      source << "if (command_data.rootsig_base)\n"
                "for (uint word = 0; word < command_data.rootsig_qwords_stride; word++)\n"
                "rootsig_qwords[word] = command_data.rootsig_base[word];\n";
    if (!is_compute && UpdateVertexBuffers)
      source
          << "if (command_data.vertex_base)\n"
             "for (uint slot = 0; slot < command_data.vertex_argbuf_stride / sizeof(mullion_vertex_buffer); slot++)\n"
             "vertex_buffer[slot] = command_data.vertex_base[slot];\n";
    auto set = [&](const char *stage, uint32_t &count, const char *buffer, uint32_t index) {
      source << "cmd.set_" << stage << "_buffer(" << buffer << "," << index << ");\n";
      count = std::max(count, index + 1);
    };
    // a command that supplies its own vertex base cannot inherit the other buffers
    if (indexed || CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW) {
      source << "if (!command_data.draws) {\n";
      if (!indexed)
        source << "if (command_data.bind_vertex_base)" << (BindsBuffers() ? " " : " {\n");
      set("vertex", VertexBufferBindCount, indexed ? "&arg.draw_indexed" : "&arg.draw.start_vertex_location",
          SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      set("vertex", VertexBufferBindCount, "vertex_buffer", SM50_BINDING_INDEX_VERTEX_BUFFER);
      set("vertex", VertexBufferBindCount, "rootsig_qwords", SM50_BINDING_INDEX_ROOT_ARGUMENTS);
      set("vertex", VertexBufferBindCount, "command_data.static_samplers", SM50_BINDING_INDEX_STATIC_SAMPLERS);
      set("fragment", FragmentBufferBindCount, "rootsig_qwords", SM50_BINDING_INDEX_ROOT_ARGUMENTS);
      set("fragment", FragmentBufferBindCount, "command_data.static_samplers",
          SM50_BINDING_INDEX_STATIC_SAMPLERS);
      source << "if (command_data.pixel_statistics) ";
      set("fragment", FragmentBufferBindCount, "command_data.pixel_statistics",
          SM50_BINDING_INDEX_PIPELINE_STATISTICS);
      set("fragment", FragmentBufferBindCount, "command_data.depth_ranges", SM50_BINDING_INDEX_DEPTH_RANGES);
      set("vertex", VertexBufferBindCount, "command_data.raster_scale", SM50_BINDING_INDEX_RASTER_SCALE);
      // only a view instanced pipeline's commands have room for the view (EncodeIndirectRenderCommand)
      uint32_t views = 0;
      source << "if (command_data.view_instance) {\n";
      set("vertex", views, "command_data.view_instance", SM50_BINDING_INDEX_VIEW_INSTANCE);
      set("fragment", views, "command_data.view_instance", SM50_BINDING_INDEX_VIEW_INSTANCE);
      source << "}\n";
      // the pass reserves just the fragment slots its shader reads (FragmentBindings)
      source << "bind_fragment_inputs(cmd, command_data.fragment_inputs, "
             << SM50_BINDING_INDEX_DEPTH_BOUNDS << ", " << SM50_BINDING_INDEX_DEPTH_BOUNDS_SAMPLES << ", "
             << SM50_BINDING_INDEX_SHADING_RATE << ", " << SM50_BINDING_INDEX_SHADING_RATE_IMAGE << ");\n";
      if (!BindsBuffers())
        source << "}\n";
      source << "}\n";
    }

    auto statistics = [&](bool indexed) {
      const char *arguments = indexed ? "arg.draw_indexed" : "arg.draw";
      source << "if (command_data.statistics && command_data.statistics_first && !command_data.statistics_cuts) {\n"
             << "ulong vertices = " << arguments
             << (indexed ? ".index_count_per_instance" : ".vertex_count_per_instance") << ", instances = " << arguments
             << ".instance_count;\n"
                "ulong first = command_data.statistics_first, step = command_data.statistics_step;\n"
                "ulong primitives = vertices >= first ? (vertices - first) / step + 1 : 0;\n";
      source << "command_data.statistics[i].vertices = vertices * instances;\n"
                "command_data.statistics[i].primitives = primitives * instances;\n}\n";
    };

    for (unsigned i = 0; i < pDesc->NumArgumentDescs; i++) {
      auto &arg = pDesc->pArgumentDescs[i];
      switch (arg.Type) {
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: {
        statistics(false);
        most("draw", "vertex_count_per_instance", "start_vertex_location", "start_vertex_location");
        tessellate(
            "draw", "vertex_count_per_instance", "&command_data.view",
            sizeof(D3D12_DRAW_ARGUMENTS) / sizeof(UINT)
        );
        source << "cmd.draw_primitives((primitive_type)command_data.primitive_type, "
                  "arg.draw.start_vertex_location, "
                  "arg.draw.vertex_count_per_instance, arg.draw.instance_count, "
                  "arg.draw.start_instance_location);\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: {
        statistics(true);
        most("draw_indexed", "index_count_per_instance", "start_index_location", "base_vertex_location");
        source << "device d3d12_index_buffer_view *view = "
               << (UpdateIndexBuffer ? "arg.ib.buffer ? &arg.ib : &command_data.view" : "&command_data.view") << ";\n";
        tessellate("draw_indexed", "index_count_per_instance", "view", sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) / sizeof(UINT));
        // one command per draw. an index outside the view may still be part of a triangle or strip.
        source << "{\n"
                  "auto draw = arg.draw_indexed;\n"
                  "uint vertices = draw.index_count_per_instance;\n"
                  "if (!vertices || !draw.instance_count) return;\n"
                  "bool wide = view->format == " << DXGI_FORMAT_R32_UINT << ";\n"
                  "uint stride = wide ? sizeof(uint) : sizeof(ushort);\n"
                  "uint start = draw.start_index_location * stride;\n"
                  "bool contiguous = start < view->size_in_bytes && vertices <= (view->size_in_bytes - start) / stride;\n";
        set("vertex", VertexBufferBindCount, "contiguous ? &command_data.native : view",
            SM50_BINDING_INDEX_INDEX_BUFFER);
        source << "auto type = (primitive_type)command_data.primitive_type;\n"
                  "if (!contiguous) cmd.draw_primitives(type, 0, vertices, draw.instance_count, draw.start_instance_location);\n"
                  "else {\n"
                  "auto indices = reinterpret_cast<device char *>(view->buffer) + start;\n"
                  "if (wide) cmd.draw_indexed_primitives(type, vertices, reinterpret_cast<device uint *>(indices), "
                  "draw.instance_count, draw.base_vertex_location, draw.start_instance_location);\n"
                  "else cmd.draw_indexed_primitives(type, vertices, reinterpret_cast<device ushort *>(indices), "
                  "draw.instance_count, draw.base_vertex_location, draw.start_instance_location);\n}\n}\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: {
        source << "if (command_data.statistics) command_data.statistics[i] = ulong(arg.dispatch.x) * arg.dispatch.y * "
                  "arg.dispatch.z * command_data.tgsize.x * command_data.tgsize.y * command_data.tgsize.z;\n";
        source << "if (command_data.dispatches) {\n"
                  "ulong groups = ulong(arg.dispatch.x) * arg.dispatch.y * arg.dispatch.z;\n"
                  "command_data.dispatches[i].workers = uint3(min(groups, ulong(command_data.groups_at_once)), 1, 1);\n"
                  "command_data.dispatches[i].groups = arg.dispatch;\n"
                  "} else {\n"
                  "compute_command cmd(command_data.cmd_buf, i);\n";
        if (UpdateRootArguments) {
          set("kernel", KernelBufferBindCount, "rootsig_qwords", SM50_BINDING_INDEX_ROOT_ARGUMENTS);
          set("kernel", KernelBufferBindCount, "command_data.static_samplers", SM50_BINDING_INDEX_STATIC_SAMPLERS);
        }
        source << "cmd.concurrent_dispatch_threadgroups(arg.dispatch, command_data.tgsize);\n";
        source << "}\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: {
        auto field = [&](size_t offset, const char *type, const char *value) {
          source << "*reinterpret_cast<device " << type << " *>(ray + " << offset << ") = " << value << ";\n";
        };
        field(offsetof(SM50_RAY_DISPATCH, ray_generation_record), "ulong", "arg.ray_generation_record");
        field(offsetof(SM50_RAY_DISPATCH, miss_table), "ulong", "arg.miss_table");
        field(offsetof(SM50_RAY_DISPATCH, miss_stride), "ulong", "arg.miss_stride");
        field(offsetof(SM50_RAY_DISPATCH, hit_group_table), "ulong", "arg.hit_group_table");
        field(offsetof(SM50_RAY_DISPATCH, hit_group_stride), "ulong", "arg.hit_group_stride");
        field(offsetof(SM50_RAY_DISPATCH, callable_table), "ulong", "arg.callable_table");
        field(offsetof(SM50_RAY_DISPATCH, callable_stride), "ulong", "arg.callable_stride");
        field(offsetof(SM50_RAY_DISPATCH, dimensions), "packed_uint3", "arg.ray_dimensions");
        field(offsetof(SM50_RAY_DISPATCH, pipeline_flags), "uint", "command_data.ray_flags");
        // whole threadgroups along x, which the kernel cuts to the width, and none past the threads D3D12 allows, as
        // DispatchRays
        source << "ulong ray_area = ulong(arg.ray_dimensions.x) * arg.ray_dimensions.y;\n";
        source << "if (ray_area <= " << D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS << " && ray_area * "
               << "arg.ray_dimensions.z <= " << D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS << ")\n";
        source << "threadgroups = uint3((arg.ray_dimensions.x + command_data.tgsize.x - 1) / command_data.tgsize.x, "
                  "arg.ray_dimensions.y, arg.ray_dimensions.z);\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: {
        source << "if (all(uint3(arg.dispatch_mesh) != 0))\n";
        source << "command_data.draws[i].threadgroups = arg.dispatch_mesh;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: {
        auto slot = arg.VertexBuffer.Slot;
        // the table holds the slots the pipeline's input layout uses, in order: a slot's entry is as far in as there
        // are used slots below it
        source << "if (command_data.vertex_slots >> " << slot << " & 1) vertex_buffer[popcount(command_data.vertex_slots & "
               << ((1u << slot) - 1) << "u)] = {arg.vb_" << i << ".buffer,arg.vb_" << i << ".stride_in_bytes,arg.vb_" << i
               << ".size_in_bytes};\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: {
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: {
        auto parameter_index = arg.Constant.RootParameterIndex;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        ResetRootDwords.emplace_back(offset * 2 + arg.Constant.DestOffsetIn32BitValues, arg.Constant.Num32BitValuesToSet);
        for (unsigned j = 0; j < arg.Constant.Num32BitValuesToSet; j++) {
          source << "reinterpret_cast<device uint *>(rootsig_qwords + " << offset << ")["
                 << (j + arg.Constant.DestOffsetIn32BitValues) << "] = arg.constant_" << i << "_" << j << ";\n";
        }
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: {
        auto parameter_index = arg.ConstantBufferView.RootParameterIndex;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        ResetRootDwords.emplace_back(offset * 2, 2);
        source << "rootsig_qwords[" << offset << "] = arg.cb_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: {
        auto parameter_index = arg.ShaderResourceView.RootParameterIndex;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        ResetRootDwords.emplace_back(offset * 2, 2);
        source << "rootsig_qwords[" << offset << "] = arg.srv_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
        auto parameter_index = arg.UnorderedAccessView.RootParameterIndex;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        ResetRootDwords.emplace_back(offset * 2, 2);
        source << "rootsig_qwords[" << offset << "] = arg.uav_" << i << ";\n";
        break;
      }
      default:
        return FAIL(E_INVALIDARG);
      }
    }

    source << "}\n"
              "};\n";

    if (indexed) {
      source << "[[kernel]] void count_indirect_strips(device mullion_render_command_data &data [[buffer(30)]],\n"
                "uint3 group [[threadgroup_position_in_grid]], uint lane [[thread_index_in_threadgroup]],\n"
                "uint3 group_size [[threads_per_threadgroup]]) {\n"
                "uint i = group.x, lanes = group_size.x;\n"
                "if (i >= data.max_count) return;\n"
                "uint count = data.max_count_buffer ? min(ulong(*data.max_count_buffer), data.max_count)\n"
                "                                  : data.max_count;\n"
                "if (!lane) { data.statistics[i] = {}; if (!i) *data.pixel_statistics = {}; }\n"
                "if (i >= count) return;\n"
                "device d3d12_arguments &arg = *reinterpret_cast<device d3d12_arguments *>(data.argument_buffer + i * "
             << pDesc->ByteStride << ");\n";
      if (ib_index != ~0u)
        source << "auto ib = arg.ib;\n";
      else
        source << "auto ib = data.view;\n";
      source << "ulong vertices = arg.draw_indexed.index_count_per_instance;\n"
                "ulong instances = arg.draw_indexed.instance_count;\n"
                "uint first = data.statistics_first, step = data.statistics_step;\n"
                "uint scanners = step == 1 ? lanes : 1;\n"
                "ulong length = (vertices + scanners - 1) / scanners;\n"
                "ulong lo = min(ulong(lane) * length, vertices), hi = min(lo + length, vertices);\n"
                "uint run = 0, primitives = 0, stride = ib.format == " << DXGI_FORMAT_R32_UINT
             << " ? sizeof(uint) : sizeof(ushort);\n"
                "for (ulong at = lo - min(lo, ulong(first - 1)); at < hi; at++) {\n"
                "uint offset = (arg.draw_indexed.start_index_location + uint(at)) * stride, value = 0;\n"
                "if (ib.buffer && ulong(offset) + stride <= ib.size_in_bytes) {\n"
                "auto address = reinterpret_cast<device const uchar *>(ib.buffer) + offset;\n"
                "value = stride == sizeof(uint) ? *reinterpret_cast<device const uint *>(address)\n"
                "                              : *reinterpret_cast<device const ushort *>(address);\n}\n"
                "run = value == data.statistics_cut ? 0 : run + 1;\n"
                "if (at >= lo && run >= first && (run - first) % step == 0) primitives++;\n}\n"
                "uint total = simd_sum(primitives);\n"
                "if (!lane) { data.statistics[i].vertices = vertices * instances;\n"
                "data.statistics[i].primitives = ulong(total) * instances; }\n}\n";
    }

    WMT::Reference<WMT::Error> err;
    auto lib = device_->GetMTLDevice().newLibraryWithSource(source.view(), err);

    if (!lib) {
      ERR("Failed to compile command signature resolve shader: ", err.description().getUTF8String());
      return E_FAIL;
    }

    if (indexed)
      statistics_library_ = lib;
    auto function = lib.newFunction("resolve_indirect_commands");

    if (!function) {
      ERR("Failed to create command signature resolve shader");
      return E_FAIL;
    }

    resolver = device_->GetMTLDevice().newComputePipelineState(function, err);

    if (!resolver) {
      ERR("Failed to compile command signature resolve pso: ", err.description().getUTF8String());
      return E_FAIL;
    }

    resolver_threads = resolver.maxTotalThreadsPerThreadgroup();
    return S_OK;
  };

  ~MTLD3D12CommandSignatureImpl() {
    if (resolver)
      ReleaseAfterWorkInFlight(device_, std::pair(std::move(resolver), std::move(statistics_resolver_)));
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    return QueryObject<MTLD3D12Pageable, ID3D12CommandSignature, ID3D12Pageable>(
        this, "D3D12CommandSignature", riid, ppvObject
    );
  }
};

HRESULT
CreateCommandSignature(
    MTLD3D12Device *pDevice, const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature,
    REFIID riid, void **ppCommandSignature
) {
  auto sig = Com(new MTLD3D12CommandSignatureImpl(pDevice));
  HRESULT hr = sig->Initialize(pDesc, pRootSignature);
  if (FAILED(hr))
    return hr;
  return sig->QueryInterface(riid, ppCommandSignature);
}

} // namespace mullion
