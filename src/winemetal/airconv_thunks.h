#ifndef __WINEMETAL_AIRCONV_THUNKS_H
#define __WINEMETAL_AIRCONV_THUNKS_H

#include "stddef.h"
#include "airconv_public.h"
#include "winemetal_calls.h"

// Every airconv parameter block uses _Alignas(8) fixed-width fields so its layout is identical on arm64,
// ARM64EC, x86-64, and i386. Only the five SM50Compile* calls need a 32-bit thunk, to convert the guest
// SM50_SHADER_COMPILATION_ARGUMENT_DATA linked list.

struct sm50_initialize_params {
  _Alignas(8) uint64_t bytecode;
  _Alignas(8) uint64_t bytecode_size;
  _Alignas(8) uint64_t shader;
  _Alignas(8) uint64_t reflection;
  _Alignas(8) uint64_t error;
  _Alignas(8) int32_t ret;
};

struct sm50_destroy_params {
  _Alignas(8) sm50_shader_t shader;
};

struct sm50_compile_params {
  _Alignas(8) sm50_shader_t shader;
  _Alignas(8) uint64_t args;
  _Alignas(8) uint64_t func_name;
  _Alignas(8) uint64_t bitcode;
  _Alignas(8) uint64_t error;
  _Alignas(8) int32_t ret;
};

struct sm50_get_compiled_bitcode_params {
  _Alignas(8) sm50_bitcode_t bitcode;
  _Alignas(8) uint64_t data_out;
};

struct sm50_destroy_bitcode_params {
  _Alignas(8) sm50_bitcode_t bitcode;
};

struct sm50_get_error_message_params {
  _Alignas(8) sm50_error_t error;
  _Alignas(8) uint64_t buffer;
  _Alignas(8) uint64_t buffer_size;
  _Alignas(8) uint64_t ret_size;
};

struct sm50_free_error_params {
  _Alignas(8) sm50_error_t error;
};

// two stages Metal runs as one pipeline: args belong to the one that is compiled
struct sm50_compile_pair_params {
  _Alignas(8) sm50_shader_t first;
  _Alignas(8) sm50_shader_t second;
  _Alignas(8) uint64_t args;
  _Alignas(8) uint64_t func_name;
  _Alignas(8) uint64_t bitcode;
  _Alignas(8) uint64_t error;
  _Alignas(8) int32_t ret;
};

struct sm50_get_arguments_info_params {
  _Alignas(8) sm50_shader_t shader;
  _Alignas(8) uint64_t constant_buffers;
  _Alignas(8) uint64_t arguments;
};

struct sm50_get_ray_shader_params {
  _Alignas(8) sm50_shader_t shader;
  _Alignas(8) uint64_t name;
  _Alignas(8) uint64_t name_size;
  _Alignas(8) uint64_t info;
  _Alignas(8) uint32_t index;
  _Alignas(8) int32_t ret;
};

struct sm50_compile_ray_dispatcher_params {
  _Alignas(8) uint64_t shaders;
  _Alignas(8) uint64_t bitcode;
  _Alignas(8) uint64_t error;
  _Alignas(8) uint32_t dispatcher;
  _Alignas(8) uint32_t shader_count;
  _Alignas(8) uint32_t table;
  _Alignas(8) uint32_t metal_version;
  _Alignas(8) int32_t ret;
};

#endif
