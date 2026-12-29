#ifndef __WINEMETAL_THUNKS_H
#define __WINEMETAL_THUNKS_H

#include "winemetal.h"

#define WMT_FIELD_MB_VAL(type, name)      _Alignas(8) type name;
#define WMT_FIELD_MB_DEF(type, name, def) _Alignas(8) type name;
#define WMT_FIELD_MB_OBJ(cls, name)       _Alignas(8) obj_handle_t name;
#define WMT_FIELD_MB_REF(type, name)      _Alignas(8) uint64_t name;
#define WMT_FIELD_MB_CREF(type, name)     _Alignas(8) uint64_t name;
#define WMT_FIELD_MB_OUT(type, name)     _Alignas(8) uint64_t name;
#define WMT_FIELD_MB_ERR(name)            _Alignas(8) uint64_t name;
#define WMT_FIELD_MB_PTR(type, name)      _Alignas(8) uint64_t name;
#define WMT_FIELD_EMPTY

#define WMT_DFIELD_MB_VAL(type, name)      _Alignas(8) type name;
#define WMT_DFIELD_MB_DEF(type, name, def) _Alignas(8) type name;
#define WMT_DFIELD_MB_OBJ(cls, name)       _Alignas(8) obj_handle_t name;
#define WMT_DFIELD_MB_REF(type, name)      _Alignas(8) uint64_t name;
#define WMT_DFIELD_MB_CREF(type, name)     _Alignas(8) uint64_t name;
#define WMT_DFIELD_MB_OUT(type, name)     _Alignas(8) uint64_t name;
#define WMT_DFIELD_MB_ERR(name)            _Alignas(8) uint64_t name;
#define WMT_DFIELD_MB_PTR(type, name)      _Alignas(8) uint64_t name;
#define WMT_DFIELD_EMPTY                _Alignas(8) uint64_t _unused;

#define MB_R(name, ret, params)                                                                                        \
  struct wmt_call_##name {                                                                                             \
    WMT_MAP(WMT_FIELD_, WMT_EMPTY, params)                                                                             \
    _Alignas(8) ret _ret;                                                                                              \
  };
#define MB_D(name, params)                                                                                             \
  struct wmt_call_##name {                                                                                             \
    WMT_MAP(WMT_DFIELD_, WMT_EMPTY, params)                                                                            \
  };
#define MB_X(name)
#define MB_T(name)
WMT_EXPAND_CALLS
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T

// handwritten parameter blocks for the X entries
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
