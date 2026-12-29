/**
 * ntdll private definitions
 */
#include "winternl.h"

#ifndef __WINE_WINE_UNIXLIB_H
#define __WINE_WINE_UNIXLIB_H

typedef UINT64 unixlib_handle_t;

extern NTSTATUS WINAPI __wine_unix_call(unixlib_handle_t handle,
                                        unsigned int code, void *args);

extern unixlib_handle_t __wine_unixlib_handle;
extern NTSTATUS(WINAPI *__wine_unix_call_dispatcher)(unixlib_handle_t,
                                                     unsigned int, void *);
extern NTSTATUS WINAPI __wine_init_unix_call(void);

#define WINE_UNIX_CALL_UNTIMED(code, args)                                     \
  __wine_unix_call_dispatcher(__wine_unixlib_handle, (code), (args))
/* MULLION_DIAG=profile times every call by its code (winemetal_thunks.c,
 * WMTDiagCallTotals) */
extern int wmt_diag_calls;
extern NTSTATUS wmt_diag_call(unsigned int code, void *args);
#define WINE_UNIX_CALL(code, args)                                                                                     \
  ((code) != WMTUnix_WMTDiagNow && wmt_diag_calls ? wmt_diag_call((code), (args))                                      \
                                                  : WINE_UNIX_CALL_UNTIMED((code), (args)))

#endif /* __WINE_WINE_UNIXLIB_H */
