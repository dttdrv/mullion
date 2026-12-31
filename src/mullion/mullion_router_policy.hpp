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

/* The router's rule set, on its own: no configuration, no logger, no Wine, no GPU. What a generation is offered for
 * is decided here and nowhere else, so every rule can be run by a host test (tests/host/router.cpp) and read by
 * whoever has to answer for a refusal. mullion_router.hpp is the Windows side that feeds it.

 * Only an application's request is routed. The layer that made it identifies itself across the DLL boundary. */

#pragma once

#include <cstdint>
#include <string>

namespace mullion::router {

enum class Api { D3D9, D3D10, D3D11, D3D12 };

// private tags on the D3D11 creation call, stripped from GetCreationFlags
inline constexpr uint32_t d3d9_layer = 1u << 30;
inline constexpr uint32_t d3d10_layer = 1u << 31;
inline constexpr uint32_t layer_mask = d3d9_layer | d3d10_layer;

inline const char *
name(Api api) {
  switch (api) {
  case Api::D3D9: return "d3d9";
  case Api::D3D10: return "d3d10";
  case Api::D3D11: return "d3d11";
  case Api::D3D12: return "d3d12";
  }
  return "?";
}

/* what a request is, as far as the entry point that received it can see. The Ex and On12 forms are carried because a
 * title that asks for one is telling us what it expects; neither changes which generation answers. */
struct Request {
  Api api = Api::D3D11;
  bool extended = false;
  bool on12 = false;
  // the highest feature level the request names, as a D3D_FEATURE_LEVEL value; 0 when it names none
  uint32_t feature_level = 0;
};

// a generation's name as the environment spells it: the variables are the API's capitals, the configuration option
// its lowercase, and a reason that names the wrong one of the two sends a reader to a variable that does not exist
inline std::string
environment_name(Api api) {
  std::string out = "MULLION_ROUTER_";
  for (const char *c = name(api); *c; c++)
    out += char(*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
  return out;
}

namespace policy {

/* which kind of input gave the answer. Precedence, highest first: the environment, then the configuration (which has
 * already merged the built-in per-title profile and the mullion.conf [App.exe] section), then what this build can
 * actually do, then offering. */
enum class Source : uint8_t { Default, Derived, Config, Environment };

inline const char *
name(Source source) {
  switch (source) {
  case Source::Default: return "default";
  case Source::Derived: return "this build";
  case Source::Config: return "configuration";
  case Source::Environment: return "environment";
  }
  return "?";
}

// a generation's setting: follow this build's rule, refuse it, or offer it whatever the rule says
enum class Setting : uint8_t { Follow, Refuse, Offer };

struct Input {
  // what `router.d3d9` and its siblings say, merged from mullion.conf, its [App.exe] section and the built-in
  // profiles; Follow where none of them names it
  Setting settings[4] = {Setting::Follow, Setting::Follow, Setting::Follow, Setting::Follow};
  // what MULLION_ROUTER_* says; Follow when the variable is not set or says auto
  Setting environment[4] = {Setting::Follow, Setting::Follow, Setting::Follow, Setting::Follow};
  Request request;
  bool process_is_32_bit = false;
  bool refuse_32_bit_d3d12 = false;
};

struct Decision {
  bool offer = true;
  Source source = Source::Default;
  // what was decided and which rule gave it, as one line for the log and the record
  std::string reason;
};

inline Decision
decide(const Input &input) {
  const unsigned which = unsigned(input.request.api);
  const std::string api(name(input.request.api));
  Decision decision;

  // the environment first: it is what a launcher or a person sets to mean "this, now", for one process
  if (input.environment[which] != Setting::Follow) {
    decision.offer = input.environment[which] == Setting::Offer;
    decision.source = Source::Environment;
    decision.reason = api + " is " + (decision.offer ? "offered" : "refused") + " by " + environment_name(input.request.api);
    return decision;
  }

  // then the configuration, which is where a per-title profile speaks
  if (input.settings[which] != Setting::Follow) {
    decision.offer = input.settings[which] == Setting::Offer;
    decision.source = Source::Config;
    decision.reason = api + " is " + (decision.offer ? "offered" : "refused") + " by router." + api;
    return decision;
  }

  if (input.refuse_32_bit_d3d12 && input.request.api == Api::D3D12 && input.process_is_32_bit) {
    decision.offer = false;
    decision.source = Source::Derived;
    decision.reason = api + " is refused by the 32-bit process rule";
    return decision;
  }

  decision.offer = true;
  decision.source = Source::Default;
  decision.reason = api + " is offered";
  return decision;
}

} // namespace policy
} // namespace mullion::router
