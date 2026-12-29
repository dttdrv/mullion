#include <limits.h>
#include <string.h>
#include "bridge_internal.h"

static inline void *
UInt64ToPtr(uint64_t v) {
  return (void *)(uintptr_t)v;
}

typedef int (*stage_pair_compiler)(
    sm50_shader_t, sm50_shader_t, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *,
    sm50_error_t *
);

NTSTATUS
thunk_SM50Initialize(void *args) {
  struct sm50_initialize_params *params = args;
  params->ret = SM50Initialize(
      UInt64ToPtr(params->bytecode), (size_t)params->bytecode_size, UInt64ToPtr(params->shader),
      UInt64ToPtr(params->reflection), UInt64ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50Destroy(void *args) {
  struct sm50_destroy_params *params = args;
  SM50Destroy(params->shader);
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50Compile(void *args) {
  struct sm50_compile_params *params = args;
  params->ret = SM50Compile(
      params->shader, UInt64ToPtr(params->args), UInt64ToPtr(params->func_name), UInt64ToPtr(params->bitcode),
      UInt64ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50GetCompiledBitcode(void *args) {
  struct sm50_get_compiled_bitcode_params *params = args;
  SM50GetCompiledBitcode(params->bitcode, UInt64ToPtr(params->data_out));
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50DestroyBitcode(void *args) {
  struct sm50_destroy_bitcode_params *params = args;
  SM50DestroyBitcode(params->bitcode);
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50GetErrorMessage(void *args) {
  struct sm50_get_error_message_params *params = args;
  params->ret_size = SM50GetErrorMessage(params->error, UInt64ToPtr(params->buffer), (size_t)params->buffer_size);
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50FreeError(void *args) {
  struct sm50_free_error_params *params = args;
  SM50FreeError(params->error);
  return STATUS_SUCCESS;
}

static NTSTATUS
compile_pair(struct sm50_compile_pair_params *params, stage_pair_compiler compile) {
  params->ret = compile(
      params->first, params->second, UInt64ToPtr(params->args), UInt64ToPtr(params->func_name),
      UInt64ToPtr(params->bitcode), UInt64ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50CompileTessellationPipelineHull(void *args) {
  return compile_pair(args, SM50CompileTessellationPipelineHull);
}

NTSTATUS
thunk_SM50CompileTessellationPipelineDomain(void *args) {
  return compile_pair(args, SM50CompileTessellationPipelineDomain);
}

NTSTATUS
thunk_SM50CompileGeometryPipelineVertex(void *args) {
  return compile_pair(args, SM50CompileGeometryPipelineVertex);
}

NTSTATUS
thunk_SM50CompileGeometryPipelineGeometry(void *args) {
  return compile_pair(args, SM50CompileGeometryPipelineGeometry);
}

NTSTATUS
thunk_SM50GetArgumentsInfo(void *args) {
  struct sm50_get_arguments_info_params *params = args;
  SM50GetArgumentsInfo(params->shader, UInt64ToPtr(params->constant_buffers), UInt64ToPtr(params->arguments));
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50CompileRayDispatcher(void *args) {
  struct sm50_compile_ray_dispatcher_params *params = args;
  params->ret = SM50CompileRayDispatcher(
      params->dispatcher, UInt64ToPtr(params->shaders), params->shader_count, params->table, params->metal_version,
      UInt64ToPtr(params->bitcode), UInt64ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

NTSTATUS
thunk_SM50GetRayShader(void *args) {
  struct sm50_get_ray_shader_params *params = args;
  params->ret = SM50GetRayShader(
      params->shader, params->index, UInt64ToPtr(params->name), (size_t)params->name_size, UInt64ToPtr(params->info)
  );
  return STATUS_SUCCESS;
}

#ifndef MULLION_NATIVE

static inline void *
UInt32ToPtr(uint32_t v) {
  return (void *)(uint64_t)v;
}

struct SM50_SHADER_COMMON_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_SHADER_METAL_VERSION metal_version;
  enum SM50_SHADER_FLAG flags;
  uint32_t simd_width;
};

struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct SM50_SHADER_IA_INPUT_LAYOUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  uint32_t elements;
};

struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  struct SM50_PIXEL_SHADER_STATE state;
};

struct SM50_SHADER_GS_PASS_THROUGH_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t DataEncoded;
  };
  bool RasterizationDisabled;
  bool ClipDistanceVaryings;
  bool CullDistanceVaryings;
};

struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  bool strip_topology;
  bool strip_cut;
  uint32_t strip_cut_index;
  uint32_t input_primitive;
  bool pass_through;
  bool pipeline_statistics;
  bool clip_distance_varyings;
  bool cull_distance_varyings;
  bool quad_lines;
  bool diamond_lines;
  bool depth_bias;
  bool barycentrics;
  bool conservative;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool mesh_only;
  bool conservative_hull;
  bool conservative_inner;
};

struct SM50_SHADER_STREAM_OUTPUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t num_elements;
  uint32_t elements;
  uint32_t strides[4];
  uint32_t rasterized_stream;
  bool counting;
  bool single_pass;
};

struct SM50_SHADER_PSO_TESSELLATOR_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t max_potential_tess_factor;
  uint32_t mesh_vertex_size;
  uint32_t max_mesh_threadgroups;
  sm50_shader_t geometry;
  bool conservative;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool barycentrics;
};

struct SM50_SHADER_ROOT_SIGNATURE_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t bytecode;
  uint32_t bytecode_length;
  uint64_t static_samplers;
};

struct SM50_SHADER_MESH_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t pixel_shader_bytecode;
  bool conservative;
  bool amplified;
  uint32_t triangles;
  uint32_t slices;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool barycentrics;
};

struct SM50_SHADER_RAY_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t name;
};

struct SM50_SHADER_LIBRARIES_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t libraries;
  uint32_t count;
};

struct SM50_SHADER_ROOT_CONSTANTS_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t parameter;
  uint32_t count;
  uint32_t values;
};

// airconv's argument() reads the first node of each type. both signatures can be present in one call.
struct sm50_arguments32 {
  void *first;
  struct SM50_SHADER_COMMON_DATA common;
  struct SM50_SHADER_PSO_PIXEL_SHADER_DATA pixel;
  struct SM50_SHADER_IA_INPUT_LAYOUT_DATA layout;
  struct SM50_SHADER_GS_PASS_THROUGH_DATA pass_through;
  struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry;
  struct SM50_SHADER_PSO_TESSELLATOR_DATA tessellator;
  struct SM50_SHADER_STREAM_OUTPUT_DATA stream_output;
  struct SM50_SHADER_MESH_SHADER_DATA mesh;
  struct SM50_SHADER_RAY_SHADER_DATA ray;
  struct SM50_SHADER_LIBRARIES_DATA libraries;
  struct SM50_SHADER_ROOT_CONSTANTS_DATA constants;
  struct SM50_SHADER_ROOT_SIGNATURE_DATA signature, signature2;
};

#define SM50_ARGUMENT32(name, slot)                                                                                    \
  const struct name##32 *src = (const void *)args32;                                                                   \
  struct name *data = (slot);                                                                                          \
  *tail = data;                                                                                                        \
  tail = &data->next

// arguments that carry guest pointers or an opaque 64-bit shader handle
static void **
sm50_compilation_argument32_convert(
    struct sm50_arguments32 *out, const struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32,
    enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type, void **tail
) {
  switch (type) {
  case SM50_SHADER_IA_INPUT_LAYOUT: {
    SM50_ARGUMENT32(SM50_SHADER_IA_INPUT_LAYOUT_DATA, &out->layout);
    data->type = type;
    data->slot_mask = src->slot_mask;
    data->index_buffer_format = src->index_buffer_format;
    data->num_elements = src->num_elements;
    data->elements = UInt32ToPtr(src->elements);
    if (data->num_elements && !data->elements)
      return NULL;
    break;
  }
  case SM50_SHADER_PSO_TESSELLATOR: {
    SM50_ARGUMENT32(SM50_SHADER_PSO_TESSELLATOR_DATA, &out->tessellator);
    data->type = type;
    data->max_potential_tess_factor = src->max_potential_tess_factor;
    data->mesh_vertex_size = src->mesh_vertex_size;
    data->max_mesh_threadgroups = src->max_mesh_threadgroups;
    data->geometry = src->geometry;
    data->conservative = src->conservative;
    data->flat_inputs = src->flat_inputs;
    data->noperspective_inputs = src->noperspective_inputs;
    data->barycentrics = src->barycentrics;
    break;
  }
  case SM50_SHADER_STREAM_OUTPUT: {
    SM50_ARGUMENT32(SM50_SHADER_STREAM_OUTPUT_DATA, &out->stream_output);
    data->type = type;
    data->num_elements = src->num_elements;
    data->elements = UInt32ToPtr(src->elements);
    if (data->num_elements && !data->elements)
      return NULL;
    memcpy(data->strides, src->strides, sizeof(data->strides));
    data->rasterized_stream = src->rasterized_stream;
    data->counting = src->counting;
    data->single_pass = src->single_pass;
    break;
  }
  case SM50_SHADER_MESH_SHADER: {
    SM50_ARGUMENT32(SM50_SHADER_MESH_SHADER_DATA, &out->mesh);
    data->type = type;
    data->pixel_shader_bytecode = UInt32ToPtr(src->pixel_shader_bytecode);
    data->conservative = src->conservative;
    data->amplified = src->amplified;
    data->triangles = src->triangles;
    data->slices = src->slices;
    data->flat_inputs = src->flat_inputs;
    data->noperspective_inputs = src->noperspective_inputs;
    data->barycentrics = src->barycentrics;
    break;
  }
  case SM50_SHADER_RAY_SHADER: {
    SM50_ARGUMENT32(SM50_SHADER_RAY_SHADER_DATA, &out->ray);
    data->type = type;
    data->name = UInt32ToPtr(src->name);
    break;
  }
  case SM50_SHADER_LIBRARIES: {
    SM50_ARGUMENT32(SM50_SHADER_LIBRARIES_DATA, &out->libraries);
    data->type = type;
    data->count = src->count;
    data->libraries = UInt32ToPtr(src->libraries);
    if (data->count && !data->libraries)
      return NULL;
    break;
  }
  case SM50_SHADER_ROOT_CONSTANTS: {
    SM50_ARGUMENT32(SM50_SHADER_ROOT_CONSTANTS_DATA, &out->constants);
    data->type = type;
    data->parameter = src->parameter;
    data->count = src->count;
    data->values = UInt32ToPtr(src->values);
    if (data->count && !data->values)
      return NULL;
    break;
  }
  case SM50_SHADER_ROOT_SIGNATURE:
  case SM50_SHADER_ROOT_SIGNATURE2: {
    SM50_ARGUMENT32(
        SM50_SHADER_ROOT_SIGNATURE_DATA, type == SM50_SHADER_ROOT_SIGNATURE ? &out->signature : &out->signature2
    );
    data->type = type;
    data->bytecode_length = src->bytecode_length;
    data->bytecode = UInt32ToPtr(src->bytecode);
    if (data->bytecode_length && !data->bytecode)
      return NULL;
    data->static_samplers = src->static_samplers;
    break;
  }
  default:
    return NULL;
  }
  return tail;
}

static bool
sm50_argument_chain32_convert(struct sm50_arguments32 *out, uint32_t address) {
  void **tail = &out->first;
  uint32_t seen = 0, checkpoint = 0;

  for (size_t position = 1; address; ++position) {
    // a cyclic guest chain returns to a power-of-two checkpoint without another traversal.
    if (address == checkpoint)
      return false;
    if (!(position & (position - 1)))
      checkpoint = address;

    const struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(address);
    address = args32->next;
    enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type = args32->type;
    if (type == SM50_SHADER_ARGUMENT_TYPE_MAX)
      continue;
    if (type >= sizeof(seen) * CHAR_BIT)
      return false;
    uint32_t bit = 1u << type;
    if (seen & bit)
      continue;
    seen |= bit;
    switch (type) {
    case SM50_SHADER_COMMON: {
      SM50_ARGUMENT32(SM50_SHADER_COMMON_DATA, &out->common);
      data->type = type;
      data->metal_version = src->metal_version;
      data->flags = src->flags;
      data->simd_width = src->simd_width;
      break;
    }
    case SM50_SHADER_PSO_PIXEL_SHADER: {
      SM50_ARGUMENT32(SM50_SHADER_PSO_PIXEL_SHADER_DATA, &out->pixel);
      data->type = type;
      data->state = src->state;
      break;
    }
    case SM50_SHADER_GS_PASS_THROUGH: {
      SM50_ARGUMENT32(SM50_SHADER_GS_PASS_THROUGH_DATA, &out->pass_through);
      data->type = type;
      data->Data = src->Data;
      data->RasterizationDisabled = src->RasterizationDisabled;
      data->ClipDistanceVaryings = src->ClipDistanceVaryings;
      data->CullDistanceVaryings = src->CullDistanceVaryings;
      break;
    }
    case SM50_SHADER_PSO_GEOMETRY_SHADER: {
      SM50_ARGUMENT32(SM50_SHADER_PSO_GEOMETRY_SHADER_DATA, &out->geometry);
      data->type = type;
      data->strip_topology = src->strip_topology;
      data->strip_cut = src->strip_cut;
      data->strip_cut_index = src->strip_cut_index;
      data->input_primitive = src->input_primitive;
      data->pass_through = src->pass_through;
      data->pipeline_statistics = src->pipeline_statistics;
      data->clip_distance_varyings = src->clip_distance_varyings;
      data->cull_distance_varyings = src->cull_distance_varyings;
      data->quad_lines = src->quad_lines;
      data->diamond_lines = src->diamond_lines;
      data->depth_bias = src->depth_bias;
      data->barycentrics = src->barycentrics;
      data->conservative = src->conservative;
      data->flat_inputs = src->flat_inputs;
      data->noperspective_inputs = src->noperspective_inputs;
      data->mesh_only = src->mesh_only;
      data->conservative_hull = src->conservative_hull;
      data->conservative_inner = src->conservative_inner;
      break;
    }
    default:
      tail = sm50_compilation_argument32_convert(out, args32, type, tail);
      if (!tail)
        return false;
      break;
    }
  }
  *tail = NULL;
  return true;
}

#undef SM50_ARGUMENT32

NTSTATUS
thunk32_SM50Compile(void *args) {
  struct sm50_compile_params *params = args;
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, (uint32_t)params->args))
    return STATUS_UNSUCCESSFUL;
  params->ret = SM50Compile(
      params->shader, converted.first, UInt64ToPtr(params->func_name), UInt64ToPtr(params->bitcode),
      UInt64ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

static NTSTATUS
compile_pair32(struct sm50_compile_pair_params *params, stage_pair_compiler compile) {
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, (uint32_t)params->args))
    return STATUS_UNSUCCESSFUL;
  params->ret = compile(
      params->first, params->second, converted.first, UInt64ToPtr(params->func_name), UInt64ToPtr(params->bitcode),
      UInt64ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

NTSTATUS
thunk32_SM50CompileTessellationPipelineHull(void *args) {
  return compile_pair32(args, SM50CompileTessellationPipelineHull);
}

NTSTATUS
thunk32_SM50CompileTessellationPipelineDomain(void *args) {
  return compile_pair32(args, SM50CompileTessellationPipelineDomain);
}

NTSTATUS
thunk32_SM50CompileGeometryPipelineVertex(void *args) {
  return compile_pair32(args, SM50CompileGeometryPipelineVertex);
}

NTSTATUS
thunk32_SM50CompileGeometryPipelineGeometry(void *args) {
  return compile_pair32(args, SM50CompileGeometryPipelineGeometry);
}

#endif /* MULLION_NATIVE */
