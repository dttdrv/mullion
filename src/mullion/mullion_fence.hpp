/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once
#include "mullion_api.hpp"

#include "Metal.hpp"
#include "rc/util_rc.hpp"
#include "thread.hpp"
#include "util_d3dkmt.h"
#include <atomic>
#include <cstdint>
#include <mutex>

namespace mullion {

class Fence : public RcObject<Fence> {
public:
  WMT::SharedEvent
  sharedEvent() const {
    return event_;
  }

  void
  signal(uint64_t value) {
    if (value < last_signaled_)
      reset();
    else if (value == last_signaled_)
      return;
    event_.signalValue(value);
    last_signaled_ = value;
  };

  void
  wait(uint64_t value, uint64_t timeout = ~0ULL) {
    event_.waitUntilSignaledValue(value, timeout);
  }

  MULLION_API void reset();

  MULLION_API Fence(WMT::Device device);

private:
  WMT::Device device_;
  WMT::Reference<WMT::SharedEvent> event_;
  uint64_t last_signaled_ = 0;
};

class EventListener {
public:
  MULLION_API ~EventListener();
  MULLION_API obj_handle_t Get();

private:
  std::once_flag start_;
  std::atomic<bool> ready_{false};
  obj_handle_t listener_ = NULL_OBJECT_HANDLE;
  mullion::thread thread_;
};

#ifdef _WIN32
// sharing of fences (ID3D11Fence and ID3D12Fence, CreateSharedHandle): `name` is the registered name of the event's
// mach port, false if one cannot be made
MULLION_API bool shareEvent(WMT::SharedEvent event, char (&name)[54]);
// a new handle to the fence of `event_name`, named `name` among the session's objects when it has a name
MULLION_API HRESULT shareHandle(WMT::SharedEvent event, const char (&event_name)[54], const SECURITY_ATTRIBUTES *attributes,
                    const WCHAR *name, HANDLE *handle);
// the event of a handle shareHandle made, and its registered name; none if the handle shares something else
MULLION_API WMT::Reference<WMT::SharedEvent> openSharedEvent(WMT::Device mtl, HANDLE handle, char (&event_name)[54]);
// a new NT handle to what is shared under `name` among the session's objects
MULLION_API HRESULT openHandleByName(const WCHAR *name, DWORD access, HANDLE *handle);
#endif

}; // namespace mullion
