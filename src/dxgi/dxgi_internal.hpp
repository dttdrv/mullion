#pragma once

#include "dxgi_runtime.hpp"
#include "log/log.hpp"

namespace mullion::dxgi {

struct Logger : LogFailures<Logger> {
  static void debug(const std::string &message) { file().emitMsg(LogLevel::Debug, message); }
  static void info(const std::string &message) { file().emitMsg(LogLevel::Info, message); }
  static void warn(const std::string &message) { file().emitMsg(LogLevel::Warn, message); }
  static void err(const std::string &message) { file().emitMsg(LogLevel::Error, message); }

private:
  static mullion::Logger &file() {
    static mullion::Logger instance("dxgi.log");
    return instance;
  }
};

enum class NvidiaMode {
  Disabled,
  AdapterOnly,
  Extensions,
};

extern NvidiaMode nvidia_mode;
// the vendor extension the configuration asks for, and what it needs of the prefix, once a process at the first
// factory: not in DllMain, which runs before the program has set the environment the configuration reads
void InitializeVendorExtension(HMODULE module);
} // namespace mullion::dxgi
