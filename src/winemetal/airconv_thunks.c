#define WIN_EXPORT
#include "wineunixlib.h"
#include "airconv_thunks.h"
#include "string.h"

#define SM50_PTR(p) ((uint64_t)(uintptr_t)(p))

AIRCONV_API int
SM50Initialize(
    const void *pBytecode, size_t BytecodeSize, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl,
    sm50_error_t *ppError
) {
  struct sm50_initialize_params params = {
      .bytecode = SM50_PTR(pBytecode),
      .bytecode_size = BytecodeSize,
      .shader = SM50_PTR(ppShader),
      .reflection = SM50_PTR(pRefl),
      .error = SM50_PTR(ppError),
  };
  return WINE_UNIX_CALL(WMTUnix_SM50Initialize, &params) ? -1 : params.ret;
}

AIRCONV_API void
SM50Destroy(sm50_shader_t pShader) {
  struct sm50_destroy_params params = {.shader = pShader};
  WINE_UNIX_CALL(WMTUnix_SM50Destroy, &params);
}

AIRCONV_API int
SM50Compile(
    sm50_shader_t pShader, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs, const char *FunctionName,
    sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  struct sm50_compile_params params = {
      .shader = pShader,
      .args = SM50_PTR(pArgs),
      .func_name = SM50_PTR(FunctionName),
      .bitcode = SM50_PTR(ppBitcode),
      .error = SM50_PTR(ppError),
  };
  return WINE_UNIX_CALL(WMTUnix_SM50Compile, &params) ? -1 : params.ret;
}

AIRCONV_API void
SM50GetCompiledBitcode(sm50_bitcode_t pBitcode, struct SM50_COMPILED_BITCODE *pData) {
  struct sm50_get_compiled_bitcode_params params = {.bitcode = pBitcode, .data_out = SM50_PTR(pData)};
  WINE_UNIX_CALL(WMTUnix_SM50GetCompiledBitcode, &params);
}

AIRCONV_API void
SM50DestroyBitcode(sm50_bitcode_t pBitcode) {
  struct sm50_destroy_bitcode_params params = {.bitcode = pBitcode};
  WINE_UNIX_CALL(WMTUnix_SM50DestroyBitcode, &params);
}

AIRCONV_API size_t
SM50GetErrorMessage(sm50_error_t pError, char *pBuffer, size_t BufferSize) {
  // a call that failed without an error is one that faulted: Wine ends such a unix call with a status
  // (the handle is a pointer in a 64-bit build and a 64-bit value in a 32-bit one)
  static const sm50_error_t none;
  if (!memcmp(&pError, &none, sizeof(none))) {
    static const char faulted[] = "the shader compiler faulted";
    size_t size = BufferSize < sizeof(faulted) ? BufferSize : sizeof(faulted);
    memcpy(pBuffer, faulted, size);
    return size ? size - 1 : 0;
  }
  struct sm50_get_error_message_params params = {
      .error = pError, .buffer = SM50_PTR(pBuffer), .buffer_size = BufferSize
  };
  WINE_UNIX_CALL(WMTUnix_SM50GetErrorMessage, &params);
  return (size_t)params.ret_size;
}

AIRCONV_API void
SM50FreeError(sm50_error_t pError) {
  struct sm50_free_error_params params = {.error = pError};
  WINE_UNIX_CALL(WMTUnix_SM50FreeError, &params);
}

static int
compile_pair(
    unsigned int call, sm50_shader_t first, sm50_shader_t second, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *args,
    const char *name, sm50_bitcode_t *bitcode, sm50_error_t *error
) {
  struct sm50_compile_pair_params params = {
      .first = first,
      .second = second,
      .args = SM50_PTR(args),
      .func_name = SM50_PTR(name),
      .bitcode = SM50_PTR(bitcode),
      .error = SM50_PTR(error),
  };
  return WINE_UNIX_CALL(call, &params) ? -1 : params.ret;
}

AIRCONV_API int
SM50CompileTessellationPipelineHull(
    sm50_shader_t pVertexShader, sm50_shader_t pHullShader,
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pHullShaderArgs, const char *FunctionName, sm50_bitcode_t *ppBitcode,
    sm50_error_t *ppError
) {
  return compile_pair(
      WMTUnix_SM50CompileTessellationPipelineHull, pVertexShader, pHullShader, pHullShaderArgs, FunctionName,
      ppBitcode, ppError
  );
}

AIRCONV_API int
SM50CompileTessellationPipelineDomain(
    sm50_shader_t pHullShader, sm50_shader_t pDomainShader,
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pDomainShaderArgs, const char *FunctionName,
    sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return compile_pair(
      WMTUnix_SM50CompileTessellationPipelineDomain, pHullShader, pDomainShader, pDomainShaderArgs, FunctionName,
      ppBitcode, ppError
  );
}

AIRCONV_API int
SM50CompileGeometryPipelineVertex(
    sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pVertexShaderArgs, const char *FunctionName,
    sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return compile_pair(
      WMTUnix_SM50CompileGeometryPipelineVertex, pVertexShader, pGeometryShader, pVertexShaderArgs, FunctionName,
      ppBitcode, ppError
  );
}

AIRCONV_API int
SM50CompileGeometryPipelineGeometry(
    sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pGeometryShaderArgs, const char *FunctionName,
    sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return compile_pair(
      WMTUnix_SM50CompileGeometryPipelineGeometry, pVertexShader, pGeometryShader, pGeometryShaderArgs, FunctionName,
      ppBitcode, ppError
  );
}

AIRCONV_API void
SM50GetArgumentsInfo(
    sm50_shader_t pShader, struct MTL_SM50_SHADER_ARGUMENT *pConstantBuffers,
    struct MTL_SM50_SHADER_ARGUMENT *pArguments
) {
  struct sm50_get_arguments_info_params params = {
      .shader = pShader, .constant_buffers = SM50_PTR(pConstantBuffers), .arguments = SM50_PTR(pArguments)
  };
  WINE_UNIX_CALL(WMTUnix_SM50GetArgumentsInfo, &params);
}

AIRCONV_API int
SM50GetRayShader(
    sm50_shader_t pShader, uint32_t Index, char *pName, size_t NameSize, struct SM50_RAY_SHADER_INFO *pInfo
) {
  struct sm50_get_ray_shader_params params = {
      .shader = pShader,
      .name = SM50_PTR(pName),
      .name_size = NameSize,
      .info = SM50_PTR(pInfo),
      .index = Index,
  };
  WINE_UNIX_CALL(WMTUnix_SM50GetRayShader, &params);
  return params.ret;
}

AIRCONV_API int
SM50CompileRayDispatcher(
    enum SM50_RAY_DISPATCHER Dispatcher, const struct SM50_RAY_DISPATCHED_SHADER *pShaders, uint32_t ShaderCount,
    uint32_t Table, enum SM50_SHADER_METAL_VERSION MetalVersion, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  struct sm50_compile_ray_dispatcher_params params = {
      .shaders = SM50_PTR(pShaders),
      .bitcode = SM50_PTR(ppBitcode),
      .error = SM50_PTR(ppError),
      .dispatcher = Dispatcher,
      .shader_count = ShaderCount,
      .table = Table,
      .metal_version = MetalVersion,
  };
  return WINE_UNIX_CALL(WMTUnix_SM50CompileRayDispatcher, &params) ? -1 : params.ret;
}
