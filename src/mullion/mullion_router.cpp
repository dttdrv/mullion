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

/* The router: which Direct3D generation answers a request, and why.

 * A game loads only the libraries its calls touch, but it also asks for generations it does not render with -- a
 * launcher that probes D3D9, a video player that makes a D3D9Ex device for Bink -- and a generation whose device
 * would not serve the title is better refused cleanly, with the error the API documents for "no such device here",
 * than half-offered.
 *
 * The rule set itself is mullion_router_policy.hpp, which needs nothing but its input so a host test can run every
 * rule. This file is the Windows side: it reads the configuration and the environment into that input, asks,
 * logs the answer with the rule that gave it, and appends the request and the answer to the per-title record in the
 * trace folder. */

#include "mullion_router.hpp"

#include "config/config.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "util_env.hpp"
#include "util_string.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace mullion {

static Logger &
LoaderLog() {
  static Logger log("d3d11-loader.log");
  return log;
}

void
ReportDeviceError(const char *message) {
  LoaderLog().emitMsg(LogLevel::Error, str::format("D3D11CreateDevice: ", message));
}

void
WarnUnsupportedDriver(uint32_t driver) {
  LoaderLog().emitMsg(LogLevel::Warn, str::format("D3D11CreateDevice: Unsupported driver type ", driver));
}

namespace router {
namespace {

const char *
bitness() {
#ifdef __arm64ec__
  return "ARM64EC";
#elif defined(__i386__)
  return "i386";
#else
  return "arm64";
#endif
}

// what one word of the environment means. A refusal says so (0, false, off, no); "auto" means the same as not
// naming it, which is how a launcher can ask for this build's rule explicitly; case does not matter, and anything
// else offers.
policy::Setting
parse_environment(std::string lower) {
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return char(std::tolower(c)); });
  if (lower.empty() || lower == "auto")
    return policy::Setting::Follow;
  if (lower == "0" || lower == "false" || lower == "off" || lower == "no")
    return policy::Setting::Refuse;
  return policy::Setting::Offer;
}

// the feature level a request named, as the record writes it: D3D_FEATURE_LEVEL's own major.minor
std::string
feature_level_text(uint32_t level) {
  if (!level)
    return "none";
  return std::to_string(level >> 12) + "_" + std::to_string((level >> 8) & 0xfu);
}

// the per-title record: one line a request, in the folder docs/tracing.md describes. It is written while any trace
// category is on or when MULLION_ROUTER_RECORD is set, so a plain run leaves no files behind.
void
record(const Request &request, const policy::Decision &decision) {
  const std::string directory = trace::WindowsDirectory();
  if (directory.empty())
    return;
  FILE *file = fopen((directory + "\\router.log").c_str(), "at");
  if (!file)
    return;
  fprintf(file, "%s %s feature_level=%s extended=%s on12=%s by=%s: %s\n", name(request.api),
          decision.offer ? "offer" : "refuse", feature_level_text(request.feature_level).c_str(),
          request.extended ? "1" : "0", request.on12 ? "1" : "0", policy::name(decision.source),
          decision.reason.c_str());
  fclose(file);
}

// read the process configuration once. launchers can change the environment between requests.
struct Route {
  policy::Setting setting;
  std::string variable;
};

const Route &
route_for(Api requested) {
  static const auto routes = [] {
    std::array<Route, std::size(policy::Input{}.settings)> result;
    Config &config = Config::getInstance();
    for (unsigned at = 0; at < result.size(); ++at) {
      const Api api = Api(at);
      const auto setting = config.getOption<Tristate>((std::string("router.") + name(api)).c_str(), Tristate::Auto);
      result[at].setting = setting == Tristate::False ? policy::Setting::Refuse
                            : setting == Tristate::True ? policy::Setting::Offer
                                                       : policy::Setting::Follow;
      result[at].variable = environment_name(api);
    }
    return result;
  }();
  return routes[unsigned(requested)];
}

bool
has_value(const char *name) {
#ifdef _WIN32
  // a nonempty value needs at least two bytes including the terminator
  return GetEnvironmentVariableA(name, nullptr, 0) > 1;
#else
  const char *value = std::getenv(name);
  return value && *value;
#endif
}

} // namespace

bool
offered(const Request &request, Log log) {
  const Route &route = route_for(request.api);
  policy::Input input;
  input.request = request;
  const auto which = unsigned(request.api);
  input.settings[which] = route.setting;
  if (has_value(route.variable.c_str()))
    input.environment[which] = parse_environment(env::getEnvVar(route.variable.c_str()));

  const bool recording = trace::Any() || has_value("MULLION_ROUTER_RECORD");
  const auto decision = policy::decide(input, recording);
  if (recording)
    record(request, decision);
  if (decision.source != policy::Source::Default) {
    const auto level = decision.offer ? LogLevel::Info : LogLevel::Warn;
    const auto message = str::format("routing: ", decision.reason, " (", bitness(), ", ", env::getExeName(), ")");
    if (log)
      log(level, message.c_str());
    else if (request.api == Api::D3D10) {
      static Logger core("d3d10core.log");
      core.emitMsg(level, message);
    } else {
      LoaderLog().emitMsg(level, message);
    }
  }
  return decision.offer;
}

} // namespace router
} // namespace mullion
