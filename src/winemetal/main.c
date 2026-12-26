#include "windef.h"
#include "winbase.h"
#include "wineunixlib.h"
#include "winemetal_calls.h"

void wmt_flight_main(DWORD reason, BOOL exiting);

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  // the flight recorder takes each ending thread's ring back for the next (WMTFlightRecord)
  if (reason == DLL_PROCESS_ATTACH && __wine_init_unix_call())
    return FALSE;
  // Wine starts a kill timer before the Unix atexit handlers run. Drain the native store on orderly process exit
  // while Wine still owns the last thread. A FreeLibrary in a running process leaves the queue alone.
  if (reason == DLL_PROCESS_DETACH && reserved)
    WINE_UNIX_CALL_UNTIMED(WMTUnix_CacheWriter_finish, NULL);
  wmt_flight_main(reason, reserved != NULL);
  return TRUE;
}

extern BOOL WINAPI DllMainCRTStartup(HANDLE hDllHandle, DWORD dwReason,
                                       LPVOID lpreserved);
