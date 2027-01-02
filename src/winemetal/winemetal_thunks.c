#ifdef _WIN32
#define WINEMETAL_API __declspec(dllexport)
#else
#define WINEMETAL_API
#endif

#include "winemetal_thunks.h"
#include <wineunixlib.h>
#include "assert.h"

#ifdef NDEBUG
#define UNIX_CALL(code, params) WINE_UNIX_CALL(code, params)
#else
#define UNIX_CALL(code, params)                                                                                        \
  {                                                                                                                    \
    NTSTATUS status = WINE_UNIX_CALL(code, params);                                                                    \
    assert(!status && "unix call failed");                                                                             \
  }
#endif

#define WMT_PACK_MB_VAL(type, name)      .name = name,
#define WMT_PACK_MB_DEF(type, name, def) .name = name,
#define WMT_PACK_MB_OBJ(cls, name)       .name = name,
#define WMT_PACK_MB_REF(type, name)      .name = (uint64_t)(uintptr_t)(name),
#define WMT_PACK_MB_CREF(type, name)     .name = (uint64_t)(uintptr_t)(name),
#define WMT_PACK_MB_OUT(type, name)      .name = (uint64_t)(uintptr_t)(name),
#define WMT_PACK_MB_ERR(name)            .name = (uint64_t)(uintptr_t)(name),
#define WMT_PACK_MB_PTR(type, name)      .name = (uint64_t)(uintptr_t)(name),
#define WMT_PACK_EMPTY                   0

#define MB_R(name, ret, params)                                                                                        \
  WINEMETAL_API ret name(WMT_MAP(WMT_DECL_, WMT_COMMA, params)) {                                                      \
    struct wmt_call_##name _p = {WMT_MAP(WMT_PACK_, WMT_EMPTY, params)};                                               \
    UNIX_CALL(WMTUnix_##name, &_p);                                                                                    \
    return _p._ret;                                                                                                    \
  }
#define MB_D(name, params)                                                                                             \
  WINEMETAL_API void name(WMT_MAP(WMT_DECL_, WMT_COMMA, params)) {                                                     \
    struct wmt_call_##name _p = {WMT_MAP(WMT_PACK_, WMT_EMPTY, params)};                                               \
    UNIX_CALL(WMTUnix_##name, &_p);                                                                                    \
  }
#define MB_X(name)
#define MB_T(name)
WMT_EXPAND_CALLS
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T

#ifndef MULLION_NATIVE
#include "winbase.h"

int wmt_diag_calls;
static struct WMTDiagCall diag_calls[WMTUnixCallCount];
#define MB_R(name, ...) #name,
#define MB_D(name, ...) #name,
#define MB_X(name)      #name,
#define MB_T(name)      #name,
#undef MB_RETIRED
#define MB_RETIRED(name) #name,
static const char *const call_names[] = {WMT_EXPAND_CALLS};
#undef MB_RETIRED
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T

NTSTATUS
wmt_diag_call(unsigned int code, void *args) {
  LARGE_INTEGER began, ended;
  QueryPerformanceCounter(&began);
  NTSTATUS status = WINE_UNIX_CALL_UNTIMED(code, args);
  QueryPerformanceCounter(&ended);
  InterlockedIncrement64((LONG64 *)&diag_calls[code].count);
  InterlockedAdd64((LONG64 *)&diag_calls[code].ticks, ended.QuadPart - began.QuadPart);
  return status;
}

WINEMETAL_API void
WMTDiagTimeCalls(void) {
  wmt_diag_calls = 1;
}

/* ntdll's (Wine's winternl.h): 0 is SemaphoreBasicInformation, a SEMAPHORE_BASIC_INFORMATION */
NTSYSAPI NTSTATUS WINAPI NtQuerySemaphore(HANDLE, int, void *, ULONG, ULONG *);

WINEMETAL_API int64_t
WMTDiagSemaphoreCount(void *semaphore) {
  struct {
    LONG current, maximum;
  } info;
  return NtQuerySemaphore(semaphore, 0, &info, sizeof(info), NULL) ? -1 : info.current;
}

WINEMETAL_API uint32_t
WMTDiagTakeCalls(struct WMTDiagCall *calls, uint32_t capacity) {
  uint32_t count = capacity < WMTUnixCallCount ? capacity : WMTUnixCallCount;
  for (uint32_t code = 0; code < count; code++) {
    calls[code].count = InterlockedExchange64((LONG64 *)&diag_calls[code].count, 0);
    calls[code].ticks = InterlockedExchange64((LONG64 *)&diag_calls[code].ticks, 0);
    calls[code].name = call_names[code];
  }
  return count;
}

WINEMETAL_API void
WMTDiagCallTotals(struct WMTDiagCall calls[WMTLegacyDiagCallCount]) {
  WMTDiagTakeCalls(calls, WMTLegacyDiagCallCount);
}
#endif

WINEMETAL_API obj_handle_t
WMTCopyAllDevices(void) {
  struct unixcall_copy_all_devices params = {0};
  UNIX_CALL(WMTUnix_MTLCopyAllDevices, &params);
  return params.ret;
}

WINEMETAL_API bool
MTLBinaryArchive_serialize(obj_handle_t archive, const char *url, obj_handle_t *err_out) {
  struct unixcall_mtlbinaryarchive_serialize params = {
      .archive = archive, .url = (uint64_t)(uintptr_t)url, .ret_error = NULL_OBJECT_HANDLE
  };
  NTSTATUS status = WINE_UNIX_CALL(WMTUnix_MTLBinaryArchive_serialize, &params);
  if (err_out)
    *err_out = status ? NULL_OBJECT_HANDLE : params.ret_error;
  return !status;
}
