#ifdef _WIN32
#define WINEMETAL_API __declspec(dllexport)
#else
#define WINEMETAL_API
#endif

#include "winemetal_thunks.h"
#include <wineunixlib.h>
#include "assert.h"
#include "string.h"

#ifdef NDEBUG
#define UNIX_CALL(code, params) WINE_UNIX_CALL(code, params)
#else
#define UNIX_CALL(code, params)                                                                                        \
  {                                                                                                                    \
    NTSTATUS status = WINE_UNIX_CALL(code, params);                                                                    \
    assert(!status && "unix call failed");                                                                             \
  }
#endif

#define WMT_PACK_VAL(type, name) .name = name,
#define WMT_PACK_PTR(type, name) .name = (uint64_t)(uintptr_t)(name),
#define WMT_PACK_EMPTY 0

#define WMT_STUB_R(name, ret, params)                                                                                  \
  WINEMETAL_API ret name(WMT_MAP(WMT_DECL_, WMT_COMMA, params)) {                                                      \
    struct wmt_call_##name _p = {WMT_MAP(WMT_PACK_, WMT_EMPTY, params)};                                               \
    UNIX_CALL(WMTUnix_##name, &_p);                                                                                    \
    return _p._ret;                                                                                                    \
  }
#define WMT_STUB_D(name, params)                                                                                       \
  WINEMETAL_API void name(WMT_MAP(WMT_DECL_, WMT_COMMA, params)) {                                                     \
    struct wmt_call_##name _p = {WMT_MAP(WMT_PACK_, WMT_EMPTY, params)};                                               \
    UNIX_CALL(WMTUnix_##name, &_p);                                                                                    \
  }
#define WMT_STUB_NONE(name)

WMT_UNIX_CALLS(WMT_STUB_R, WMT_STUB_D, WMT_STUB_NONE, WMT_STUB_NONE)

#undef WMT_STUB_R
#undef WMT_STUB_D
#undef WMT_STUB_NONE

#ifndef MULLION_NATIVE
#include "winbase.h"
#include "winnls.h"

int wmt_diag_calls;
static struct WMTDiagCall diag_calls[WMTUnixCallCount];
#define WMT_UNIX_CALL_NAME(name, ...) #name,
static const char *const call_names[] = {
    WMT_UNIX_CALLS(WMT_UNIX_CALL_NAME, WMT_UNIX_CALL_NAME, WMT_UNIX_CALL_NAME, WMT_UNIX_CALL_NAME)
};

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

// a thread's ring holds about its last few frames of records. a ring outlives its thread, whose records it keeps
// until the next thread that takes it writes over them
enum { kFlightRecords = 4096 };
struct flight_ring {
  struct flight_ring *next;
  DWORD owner;
  // `dumped`: the count the dump holding flight_dump_lock read and copies to, so that what threads write meanwhile
  // cannot take the room it counted for another ring's records
  int64_t written, dumped;
  struct WMTFlightEntry entries[kFlightRecords];
};
static struct flight_ring *flight_rings;
static DWORD flight_slot = TLS_OUT_OF_INDEXES;
static int64_t flight_lost;
static SRWLOCK flight_dump_lock = SRWLOCK_INIT;
static LONG flight_dumps;
// QueryPerformanceCounter is a system call in Wine on macOS (hundreds of ns a record), so records read the CPU's
// counter, which the dump scales by the QueryPerformanceCounter time since the recorder started
static uint64_t flight_started, flight_started_qpc;

static inline uint64_t
flight_ticks(void) {
#if defined(__i386__)
  return __builtin_ia32_rdtsc();
#else
  uint64_t ticks;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
  return ticks;
#endif
}
static const void *flight_exception_site;
#ifdef __arm64ec__
static const void *flight_registers_site[4];
static const void *flight_link_site;
// module addresses on the stack include old data as well as possible returns
static const void *flight_stack_site;
#endif
// flight_exception, registered while the DLL is loaded
static void *flight_handler;

WINEMETAL_API const void *
WMTFlightSite(const char *format) {
  size_t size = strlen(format) + 1;
  char *site = HeapAlloc(GetProcessHeap(), 0, size);
  if (site)
    memcpy(site, format, size);
  return site;
}

static struct flight_ring *
flight_take(void) {
  DWORD self = GetCurrentThreadId();
  struct flight_ring *ring;
  for (ring = __atomic_load_n(&flight_rings, __ATOMIC_ACQUIRE); ring; ring = ring->next)
    if (!__atomic_load_n(&ring->owner, __ATOMIC_RELAXED) && !InterlockedCompareExchange((LONG *)&ring->owner, self, 0))
      break;
  if (!ring) {
    if (!(ring = VirtualAlloc(NULL, sizeof(*ring), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)))
      return NULL;
    ring->owner = self;
    do
      ring->next = __atomic_load_n(&flight_rings, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&flight_rings, &ring->next, ring, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  }
  TlsSetValue(flight_slot, ring);
  return ring;
}

WINEMETAL_API void
WMTFlightRecord(const void *site, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  struct flight_ring *ring = flight_slot == TLS_OUT_OF_INDEXES ? NULL : TlsGetValue(flight_slot);
  if (!site || flight_slot == TLS_OUT_OF_INDEXES || (!ring && !(ring = flight_take()))) {
    InterlockedIncrement64(&flight_lost);
    return;
  }
  struct WMTFlightEntry *entry = &ring->entries[ring->written % kFlightRecords];
  entry->time = flight_ticks();
  WMT_MEMPTR_SET(entry->site, site);
  entry->args[0] = a, entry->args[1] = b, entry->args[2] = c, entry->args[3] = d;
  entry->thread = GetCurrentThreadId();
  // a dump reads what is written before the count, and may read the one record being written torn
  __atomic_store_n(&ring->written, ring->written + 1, __ATOMIC_RELEASE);
}

static int64_t
flight_kept(int64_t written) {
  return written < kFlightRecords ? written : kFlightRecords;
}

WINEMETAL_API void
WMTFlightDump(const char *reason) {
  AcquireSRWLockExclusive(&flight_dump_lock);
  uint64_t count = 0, overwritten = 0;
  struct flight_ring *rings = __atomic_load_n(&flight_rings, __ATOMIC_ACQUIRE), *ring;
  for (ring = rings; ring; ring = ring->next)
    count += flight_kept(ring->dumped = __atomic_load_n(&ring->written, __ATOMIC_ACQUIRE));
  struct WMTFlightEntry *entries =
      count ? VirtualAlloc(NULL, count * sizeof(*entries), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) : NULL;
  if (count && !entries)
    count = 0;
  uint64_t at = 0;
  for (ring = rings; ring && at < count; ring = ring->next) {
    int64_t written = ring->dumped, kept = flight_kept(written);
    for (int64_t i = written - kept; i < written; i++)
      entries[at++] = ring->entries[i % kFlightRecords];
    overwritten += written - kept;
  }
  WCHAR path[MAX_PATH];
  char executable[3 * MAX_PATH] = "";
  DWORD length = GetModuleFileNameW(NULL, path, MAX_PATH);
  WCHAR *name = path + length;
  while (name > path && name[-1] != '\\' && name[-1] != '/')
    name--;
  WideCharToMultiByte(CP_UTF8, 0, name, -1, executable, sizeof(executable), NULL, NULL);
  LARGE_INTEGER frequency, now;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&now);
  uint64_t ticks = flight_ticks(), elapsed = now.QuadPart - flight_started_qpc;
  // where MULLION_DIAG=profile writes its records, when it is set
  char directory[MAX_PATH] = "";
  if (GetEnvironmentVariableA("MULLION_DIAG_PATH", directory, sizeof(directory)) >= sizeof(directory))
    directory[0] = 0;
  struct unixcall_wmtflight_write params = {
      .reason = (uint64_t)(uintptr_t)reason,
      .directory = (uint64_t)(uintptr_t)directory,
      .executable = (uint64_t)(uintptr_t)executable,
      .records = (uint64_t)(uintptr_t)entries,
      .count = at,
      .frequency = elapsed ? (double)(ticks - flight_started) * frequency.QuadPart / elapsed : 0,
      .now = ticks,
      .lost = __atomic_load_n(&flight_lost, __ATOMIC_RELAXED),
      .overwritten = overwritten,
  };
  UNIX_CALL(WMTUnix_WMTFlightWrite, &params);
  flight_dumps++;
  if (entries)
    VirtualFree(entries, 0, MEM_RELEASE);
  ReleaseSRWLockExclusive(&flight_dump_lock);
}

// the dump's heading: what fits of `text` after what it has. a heading has no commas (it ends at the first)
static void
reason_append(char *reason, size_t size, const char *text) {
  size_t used = strlen(reason), more = strlen(text);
  if (used + more < size)
    memcpy(reason + used, text, more + 1);
}

static void
reason_hex(char *reason, size_t size, uint64_t value) {
  char text[19] = "0x", digits[16];
  int count = 0;
  do
    digits[count++] = "0123456789abcdef"[value & 15];
  while ((value >>= 4) && count < 16);
  for (int i = 0; i < count; i++)
    text[2 + i] = digits[count - 1 - i];
  text[2 + count] = 0;
  reason_append(reason, size, text);
}

// "<module>+<offset>" of an address in a loaded module; FALSE when no module holds it
static BOOL
reason_module(char *reason, size_t size, const void *address) {
  HMODULE module;
  char path[MAX_PATH];
  // the first 64 KB never hold code, and a null address would name the executable
  if ((uintptr_t)address < 0x10000)
    return FALSE;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          address, &module))
    return FALSE;
  DWORD length = GetModuleFileNameA(module, path, sizeof(path));
  if (!length || length >= sizeof(path))
    return FALSE;
  reason_append(reason, size, strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path);
  reason_append(reason, size, "+");
  reason_hex(reason, size, (uintptr_t)address - (uintptr_t)module);
  return TRUE;
}

// the dump's heading: "exception in <module>+<offset>", as the records give only an address and a module the loader
// relocated could be any of them. code no module holds (a JIT's, an unpacker's) is named by its memory, and by the
// modules of `callers`, the first return addresses on its stack (flight_exception's walk), which say who called into it
static void
flight_exception_reason(char *reason, size_t size, const void *address, const uint64_t *callers, int count) {
  MEMORY_BASIC_INFORMATION memory;
  if (!size)
    return;
  reason[0] = '\0';
  reason_append(reason, size, "exception in ");
  if (reason_module(reason, size, address))
    return;
  if (!VirtualQuery(address, &memory, sizeof(memory))) {
    reason[0] = '\0';
    reason_append(reason, size, "exception");
    return;
  }
  reason_append(reason, size, "memory ");
  reason_hex(reason, size, (uintptr_t)memory.AllocationBase);
  reason_append(reason, size, "+");
  reason_hex(reason, size, (uintptr_t)address - (uintptr_t)memory.AllocationBase);
  reason_append(reason, size, " type ");
  reason_hex(reason, size, memory.Type);
  reason_append(reason, size, " protect ");
  reason_hex(reason, size, memory.Protect);
  for (int i = 0; i < count; i++) {
    size_t used = strlen(reason);
    reason_append(reason, size, " from ");
    if (!reason_module(reason, size, (const void *)(uintptr_t)callers[i]))
      reason[used] = 0;
  }
}

// the exceptions that end a process unless it catches them: the first dumps the records before its handlers run
static LONG CALLBACK
flight_exception(EXCEPTION_POINTERS *pointers) {
  static LONG dumped;
  EXCEPTION_RECORD *record = pointers->ExceptionRecord;
  // informational and warning codes, such as OutputDebugString's, are not failures
  if ((record->ExceptionCode >> 30) != 3)
    return EXCEPTION_CONTINUE_SEARCH;
  WMTFlightRecord(flight_exception_site, record->ExceptionCode, (uint64_t)(uintptr_t)record->ExceptionAddress,
                  record->NumberParameters > 0 ? record->ExceptionInformation[0] : 0,
                  record->NumberParameters > 1 ? record->ExceptionInformation[1] : 0);
  switch (record->ExceptionCode) {
  case EXCEPTION_ACCESS_VIOLATION:
  case EXCEPTION_ILLEGAL_INSTRUCTION:
  case EXCEPTION_PRIV_INSTRUCTION:
  case EXCEPTION_IN_PAGE_ERROR:
  case EXCEPTION_STACK_OVERFLOW:
  case EXCEPTION_INT_DIVIDE_BY_ZERO:
  case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    if (!InterlockedExchange(&dumped, 1)) {
      // the first of the stack's return addresses, for the dump's heading
      uint64_t callers[8];
      int called = 0;
#ifdef __arm64ec__
      // the faulting thread's registers: what pointer it held when it faulted
      const CONTEXT *context = pointers->ContextRecord;
      WMTFlightRecord(flight_registers_site[0], context->Rip, context->Rsp, context->Rbp, context->Rax);
      WMTFlightRecord(flight_registers_site[1], context->Rbx, context->Rcx, context->Rdx, context->Rsi);
      WMTFlightRecord(flight_registers_site[2], context->Rdi, context->R8, context->R9, context->R10);
      WMTFlightRecord(flight_registers_site[3], context->R11, context->R12, context->R13, context->R14);
      // the same slot holds x87 state for an x64 instruction. decode it offline from the faulting PC
      if ((context->ContextFlags & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT) {
        const ARM64EC_NT_CONTEXT *ec = CONTAINING_RECORD(context, ARM64EC_NT_CONTEXT, AMD64_Context);
        WMTFlightRecord(flight_link_site, context->R15, ec->Lr, context->ContextFlags, context->EFlags);
      }
      MEMORY_BASIC_INFORMATION stack;
      if (VirtualQuery((const void *)context->Rsp, &stack, sizeof(stack)) && stack.State == MEM_COMMIT) {
        const uint64_t *start = (const uint64_t *)(context->Rsp & ~7ull), *at = start;
        const uint64_t *end = (const uint64_t *)((uintptr_t)stack.BaseAddress + stack.RegionSize);
        if (end - at > 4096)
          end = at + 4096;
        for (int found = 0; at < end && found < 24; at++) {
          HMODULE base;
          if (*at < 0x10000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                                   (const char *)(uintptr_t)*at, &base))
            continue;
          WMTFlightRecord(flight_stack_site, (uint64_t)((at - start) * 8), *at, (uint64_t)(uintptr_t)base,
                          *at - (uint64_t)(uintptr_t)base);
          if (called < 8)
            callers[called++] = *at;
          found++;
        }
      }
#endif
      char reason[1024];
      flight_exception_reason(reason, sizeof(reason), record->ExceptionAddress, callers, called);
      // which thread of the program's it was, by the name the program gave it (SetThreadDescription), read into the
      // stack: a crash may hold or have broken the heap GetThreadDescription allocates from
      struct {
        UNICODE_STRING name;
        WCHAR text[128];
      } description;
      // 38: ThreadNameInformation (Wine's winternl.h), which mingw's THREADINFOCLASS lacks
      if (!NtQueryInformationThread(GetCurrentThread(), (THREADINFOCLASS)38, &description, sizeof(description), NULL) &&
          description.name.Length) {
        char name[128];
        int i = 0;
        for (; i < description.name.Length / (int)sizeof(WCHAR) && i < (int)sizeof(name) - 1; i++)
          name[i] = description.name.Buffer[i] < 0x80 ? (char)description.name.Buffer[i] : '?';
        name[i] = 0;
        reason_append(reason, sizeof(reason), ", thread ");
        reason_append(reason, sizeof(reason), name);
      }
      WMTFlightDump(reason);
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

// a process that ends after a dump dumps what followed it, and MULLION_FLIGHT=exit dumps every process at its end
void
wmt_flight_main(DWORD reason, BOOL exiting) {
  switch (reason) {
  case DLL_PROCESS_ATTACH:
    flight_slot = TlsAlloc();
    LARGE_INTEGER started;
    QueryPerformanceCounter(&started);
    flight_started = flight_ticks();
    flight_started_qpc = started.QuadPart;
    flight_exception_site = WMTFlightSite("exception %#llx at %#llx, information %#llx %#llx");
#ifdef __arm64ec__
    flight_registers_site[0] = WMTFlightSite("registers rip %#llx rsp %#llx rbp %#llx rax %#llx");
    flight_registers_site[1] = WMTFlightSite("registers rbx %#llx rcx %#llx rdx %#llx rsi %#llx");
    flight_registers_site[2] = WMTFlightSite("registers rdi %#llx r8 %#llx r9 %#llx r10 %#llx");
    flight_registers_site[3] = WMTFlightSite("registers r11 %#llx r12 %#llx r13 %#llx r14 %#llx");
    flight_link_site = WMTFlightSite("registers r15 %#llx lr_or_st0_low %#llx context %#llx eflags %#llx");
    flight_stack_site = WMTFlightSite("stack rsp+%#llx: %#llx, module %#llx +%#llx");
#endif
    flight_handler = AddVectoredExceptionHandler(1, flight_exception);
    break;
  case DLL_THREAD_DETACH: {
    struct flight_ring *ring = TlsGetValue(flight_slot);
    if (ring)
      __atomic_store_n(&ring->owner, 0, __ATOMIC_RELEASE);
    break;
  }
  case DLL_PROCESS_DETACH: {
    char mode[8];
    DWORD length = GetEnvironmentVariableA("MULLION_FLIGHT", mode, sizeof(mode));
    if (exiting && (flight_dumps || (length < sizeof(mode) && !strcmp(mode, "exit"))))
      WMTFlightDump("exit");
    // unloaded while the process goes on (a launcher that loads D3D only to read the GPU's details, the Rockstar
    // Games Launcher among them): the handler must go with the DLL, or the next exception calls into freed memory,
    // faults there, and faults again in each fault until the thread's stack runs out
    if (!exiting) {
      if (flight_handler)
        RemoveVectoredExceptionHandler(flight_handler);
      flight_handler = NULL;
      if (flight_slot != TLS_OUT_OF_INDEXES)
        TlsFree(flight_slot);
      flight_slot = TLS_OUT_OF_INDEXES;
    }
    break;
  }
  }
}
#endif

WINEMETAL_API obj_handle_t
WMTCopyAllDevices() {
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
