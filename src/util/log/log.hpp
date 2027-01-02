/*
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 *
 * Derived from a part of DXVK (originally under zlib License),
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */

#pragma once

#include <fstream>
#include <string>

#include "../thread.hpp"
#include "../util_string.hpp"

namespace mullion {

enum class LogLevel : uint32_t {
  Trace = 0,
  Debug = 1,
  Info = 2,
  Warn = 3,
  Error = 4,
  None = 5,
};

using PFN_wineLogOutput = int(__cdecl *)(const char *);

template <typename Channel> struct LogFailures {
  // a failure an entry point returns, said where it is decided: the function, the code, and the source line whose
  // condition is the reason
  template <typename T>
  static T fail(T code, const char *name, const char *function, const char *file, int line) {
    Channel::warn(str::format(function, ": ", name, " (", file, ":", line, ")"));
    return code;
  }
};

// nvngx exports the out-of-line Logger entry points.
class Logger : public LogFailures<Logger> {
public:
  Logger(const std::string &file_name);
  ~Logger();

  static void trace(const std::string &message);
  static void debug(const std::string &message);
  static void info(const std::string &message);
  static void warn(const std::string &message);
  static void err(const std::string &message);
  static void log(LogLevel level, const std::string &message);

  static void log(LogLevel level, const char *message) { s_instance.emitMsg(level, message); }
  void emitMsg(LogLevel level, const std::string &message);

  static LogLevel logLevel() { return s_instance.m_minLevel; }

private:
  static Logger s_instance;

  const LogLevel m_minLevel;
  const std::string m_fileName;

  mullion::mutex m_mutex;
  std::ofstream m_fileStream;

  bool m_initialized = false;
  PFN_wineLogOutput m_wineLogOutput = nullptr;

  std::string getFileName(const std::string &base);

  static LogLevel getMinLogLevel();
};

} // namespace mullion


#define TRACE(...) Logger::trace(str::format(__VA_ARGS__))

#define DEBUG(...) Logger::debug(str::format(__VA_ARGS__))

#define WARN(...) Logger::warn(str::format(__VA_ARGS__))

#define ERR(...) Logger::err(str::format(__VA_ARGS__))

#define FAIL(code) Logger::fail(code, #code, __func__, __FILE_NAME__, __LINE__)
// a failure logged under the name of the entry point `function` that a shared helper fails for
#define FAIL_AS(function, code) Logger::fail(code, #code, function, __FILE_NAME__, __LINE__)

