#pragma once
#include "mullion_api.hpp"

#include "Metal.hpp"
#include <string>
#include <vector>

namespace mullion {

class HUDState {
public:
  MULLION_API void initialize(const std::string &heading);

#ifdef MULLION_DEBUG
  MULLION_API void begin();

  void
  printLine(const std::string &str) {
    printLine(str.c_str());
  }

  MULLION_API void printLine(const char *c_str);

  MULLION_API void end();
#endif

  HUDState(WMT::DeveloperHUDProperties hud) : hud_(hud){};

private:
  WMT::DeveloperHUDProperties hud_;
  std::vector<WMT::Reference<WMT::String>> line_labels_;
#ifdef MULLION_DEBUG
  WMT::Reference<WMT::Object> pool_;
  unsigned current_line_;
#endif
};

} // namespace mullion