/*
 * Copyright 2026 the Mullion contributors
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
#include "mullion_router_policy.hpp"

namespace mullion {

enum class LogLevel : uint32_t;

namespace router {

// D9 and D12 own their logs. their callbacks borrow the message for this call only.
using Log = void (*)(LogLevel level, const char *message);
MULLION_API bool offered(const Request &request, Log log = nullptr);

} // namespace router

MULLION_API void ReportDeviceError(const char *message);
MULLION_API void WarnUnsupportedDriver(uint32_t driver);

} // namespace mullion
