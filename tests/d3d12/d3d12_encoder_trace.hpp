#pragma once
#include "d3d12_test.hpp"
#include <filesystem>
#include <fstream>

struct EncoderCounts {
  unsigned render = 0, compute = 0;
};

// a fresh process reads the trace settings as it loads the library. its exit code checks the draws themselves.
inline EncoderCounts
count_encoders(const std::string &arguments) {
  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  auto temp_length = GetTempPathA(sizeof(temporary), temporary);
  auto exe_length = GetModuleFileNameA(nullptr, exe, sizeof(exe));
  if (!expect(temp_length && temp_length < sizeof(temporary), "invalid temporary path") ||
      !expect(exe_length && exe_length < sizeof(exe), "invalid program path") ||
      !expect(temporary_directory(temporary, "enc", directory), "no directory for the trace"))
    return {};
  if (!expect(
          SetEnvironmentVariableA("MULLION_LOG_PATH", directory) &&
              SetEnvironmentVariableA("MULLION_LOG_LEVEL", "info") &&
              SetEnvironmentVariableA("MULLION_TRACE_ENCODERS", "1") &&
              SetEnvironmentVariableA("MULLION_DIAG", nullptr),
          "cannot set up the encoder trace"
      )) {
    std::filesystem::remove_all(directory);
    return {};
  }
  auto command = std::string("\"") + exe + "\" " + arguments;
  STARTUPINFOA startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  if (!expect(
          CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
          "cannot start %s", arguments.c_str()
      )) {
    std::filesystem::remove_all(directory);
    return {};
  }
  CloseHandle(process.hThread);
  DWORD waited = WaitForSingleObject(process.hProcess, 120000), result = 1;
  if (waited != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 60000);
  }
  bool finished = GetExitCodeProcess(process.hProcess, &result);
  CloseHandle(process.hProcess);
  expect(waited == WAIT_OBJECT_0 && finished && !result, "%s: result %lu, wait %lu", arguments.c_str(), result, waited);

  EncoderCounts total;
  unsigned traced = 0;
  for (auto &entry : std::filesystem::directory_iterator(directory)) {
    std::ifstream log(entry.path());
    for (std::string line; std::getline(log, line);) {
      if (!line.starts_with("info:  D3D12 encoders"))
        continue;
      unsigned render, compute;
      if (expect(
              sscanf(line.c_str(), "info:  D3D12 encoders: render=%u compute=%u", &render, &compute) == 2,
              "invalid encoder trace: %s", line.c_str()
          )) {
        total.render += render;
        total.compute += compute;
        ++traced;
      }
    }
  }
  std::filesystem::remove_all(directory);
  expect(traced != 0, "no D3D12 encoder trace for %s", arguments.c_str());
  return total;
}
