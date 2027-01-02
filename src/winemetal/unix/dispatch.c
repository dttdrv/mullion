#include "bridge_internal.h"

#define WMT_UNPACK_MB_VAL(type, name)      _p->name
#define WMT_UNPACK_MB_DEF(type, name, def) _p->name
#define WMT_UNPACK_MB_OBJ(cls, name)       _p->name
#define WMT_UNPACK_MB_REF(type, name)      ((struct type *)(uintptr_t)_p->name)
#define WMT_UNPACK_MB_CREF(type, name)     ((const struct type *)(uintptr_t)_p->name)
#define WMT_UNPACK_MB_OUT(type, name)      ((type *)(uintptr_t)_p->name)
#define WMT_UNPACK_MB_ERR(name)            ((obj_handle_t *)(uintptr_t)_p->name)
#define WMT_UNPACK_MB_PTR(type, name)      ((type)(uintptr_t)_p->name)
#define WMT_UNPACK_EMPTY

#define MB_R(name, ret, params)                                                                                        \
  static NTSTATUS _##name(void *obj) {                                                                                 \
    struct wmt_call_##name *_p = obj;                                                                                  \
    _p->_ret = unix_##name(WMT_MAP(WMT_UNPACK_, WMT_COMMA, params));                                                   \
    return STATUS_SUCCESS;                                                                                             \
  }
#define MB_D(name, params)                                                                                             \
  static NTSTATUS _##name(void *obj) {                                                                                 \
    struct wmt_call_##name *_p = obj;                                                                                  \
    (void)_p;                                                                                                          \
    unix_##name(WMT_MAP(WMT_UNPACK_, WMT_COMMA, params));                                                              \
    return STATUS_SUCCESS;                                                                                             \
  }
#define MB_X(name)
#define MB_T(name)
WMT_EXPAND_CALLS
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T

// a mismatched older DLL must never reach an unrelated operation
static NTSTATUS
retired(void *args) {
  (void)args;
  return STATUS_UNSUCCESSFUL;
}

#undef MB_RETIRED
#define MB_RETIRED(name) &retired,
#define MB_R(name, ...) &_##name,
#define MB_D(name, ...) &_##name,
#define MB_X(name)      &_##name,
#define MB_T(name)      &thunk_##name,
__attribute__((visibility("default"))) const void *__wine_unix_call_funcs[] = {WMT_EXPAND_CALLS};
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T

#ifndef MULLION_NATIVE
// All airconv parameter blocks are _Alignas(8) fixed-width; only the 5 SM50Compile* calls need 32-bit
// argument-chain conversion.
#define thunk32_SM50Initialize          thunk_SM50Initialize
#define thunk32_SM50Destroy             thunk_SM50Destroy
#define thunk32_SM50GetCompiledBitcode  thunk_SM50GetCompiledBitcode
#define thunk32_SM50DestroyBitcode      thunk_SM50DestroyBitcode
#define thunk32_SM50GetErrorMessage     thunk_SM50GetErrorMessage
#define thunk32_SM50FreeError           thunk_SM50FreeError
#define thunk32_SM50GetArgumentsInfo    thunk_SM50GetArgumentsInfo
#define thunk32_SM50GetRayShader        thunk_SM50GetRayShader
#define thunk32_SM50CompileRayDispatcher thunk_SM50CompileRayDispatcher

#define MB_R(name, ...) &_##name,
#define MB_D(name, ...) &_##name,
#define MB_X(name)      &_##name,
#define MB_T(name)      &thunk32_##name,
__attribute__((visibility("default"))) const void *__wine_unix_call_wow64_funcs[] = {WMT_EXPAND_CALLS};
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T
#endif
