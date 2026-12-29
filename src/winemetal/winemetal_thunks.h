#ifndef __WINEMETAL_THUNKS_H
#define __WINEMETAL_THUNKS_H

#include "winemetal.h"

#define WMT_FIELD_VAL(type, name) _Alignas(8) type name;
#define WMT_FIELD_PTR(type, name) _Alignas(8) uint64_t name;
#define WMT_FIELD_EMPTY
#define WMT_DFIELD_VAL(type, name) _Alignas(8) type name;
#define WMT_DFIELD_PTR(type, name) _Alignas(8) uint64_t name;
#define WMT_DFIELD_EMPTY _Alignas(8) uint64_t _unused;

#define WMT_STRUCT_R(name, ret, params)                                                                                \
  struct wmt_call_##name {                                                                                             \
    WMT_MAP(WMT_FIELD_, WMT_EMPTY, params)                                                                             \
    _Alignas(8) ret _ret;                                                                                              \
  };
#define WMT_STRUCT_D(name, params)                                                                                     \
  struct wmt_call_##name {                                                                                             \
    WMT_MAP(WMT_DFIELD_, WMT_EMPTY, params)                                                                            \
  };
#define WMT_STRUCT_NONE(name)

WMT_UNIX_CALLS(WMT_STRUCT_R, WMT_STRUCT_D, WMT_STRUCT_NONE, WMT_STRUCT_NONE)

#undef WMT_STRUCT_R
#undef WMT_STRUCT_D
#undef WMT_STRUCT_NONE

// handwritten parameter blocks for the X entries in WMT_UNIX_CALLS
struct unixcall_copy_all_devices {
  _Alignas(8) obj_handle_t ret;
};

struct unixcall_mtlbinaryarchive_serialize {
  _Alignas(8) obj_handle_t archive;
  _Alignas(8) uint64_t url;
  _Alignas(8) obj_handle_t ret_error;
};

struct unixcall_wmtflight_write {
  _Alignas(8) uint64_t reason;
  _Alignas(8) uint64_t directory;
  _Alignas(8) uint64_t executable;
  _Alignas(8) uint64_t records;
  _Alignas(8) uint64_t count;
  _Alignas(8) uint64_t frequency;
  _Alignas(8) uint64_t now;
  _Alignas(8) uint64_t lost;
  _Alignas(8) uint64_t overwritten;
};

#endif
