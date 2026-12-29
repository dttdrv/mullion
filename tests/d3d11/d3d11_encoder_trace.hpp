#pragma once

#include "d3d11_test.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

struct ExpectedEncoder {
  std::string_view kind;
  UINT index, draws, geometry = 0, tessellation = 0;
};

// a fresh process reads the trace settings when the library loads. an empty sequence checks tracing off.
inline void
check_encoder_trace(UINT width, UINT height, std::span<const ExpectedEncoder> expected) {
  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  auto temp_length = GetTempPathA(sizeof(temporary), temporary);
  auto exe_length = GetModuleFileNameA(nullptr, exe, sizeof(exe));
  if (!expect(temp_length && temp_length < sizeof(temporary), "invalid temporary path") ||
      !expect(exe_length && exe_length < sizeof(exe), "invalid executable path") ||
      !expect(temporary_directory(temporary, "enc", directory), "temporary_directory failed"))
    return;
  SetEnvironmentVariableA("MULLION_LOG_PATH", directory);
  SetEnvironmentVariableA("MULLION_LOG_LEVEL", "info");
  SetEnvironmentVariableA("MULLION_TRACE_ENCODERS", expected.empty() ? nullptr : "1");
  SetEnvironmentVariableA("MULLION_DIAG", nullptr);
  auto command = std::string("\"") + exe + "\" child";
  STARTUPINFOA startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  if (!expect(CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
              "CreateProcessA failed")) {
    std::filesystem::remove_all(directory);
    return;
  }
  auto waited = WaitForSingleObject(process.hProcess, 60000);
  if (waited != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 60000);
  }
  DWORD status = 1;
  GetExitCodeProcess(process.hProcess, &status);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  expect(waited == WAIT_OBJECT_0 && status == 0, "child result %lu, wait %lu", status, waited);

  struct Record {
    unsigned long long seq;
    UINT index, width, height, draws, geometry, tessellation;
    char kind[16];
  };
  std::vector<Record> records;
  for (const auto &entry : std::filesystem::directory_iterator(directory)) {
    std::ifstream file(entry.path());
    if (!expect(file.is_open(), "cannot open trace log"))
      continue;
    for (std::string line; std::getline(file, line);) {
      constexpr std::string_view prefix = "info:  encoder ";
      if (!line.starts_with(prefix))
        continue;
      Record record{};
      int end = 0;
      auto text = line.substr(prefix.size());
      if (expect(sscanf(text.c_str(), "%15s %llu.%u: %ux%u, %u draws (%u geometry, %u tessellation)%n", record.kind,
                        &record.seq, &record.index, &record.width, &record.height, &record.draws, &record.geometry,
                        &record.tessellation, &end) == 8 && std::cmp_equal(end, text.size()),
                 "invalid trace: %s", line.c_str()))
        records.push_back(record);
    }
    expect(file.eof(), "trace log read failed");
  }
  std::filesystem::remove_all(directory);
  std::ranges::sort(records, [](const auto &a, const auto &b) {
    return std::tie(a.seq, a.index) < std::tie(b.seq, b.index);
  });
  expect(records.size() == expected.size(), "got %zu render traces, expected %zu", records.size(), expected.size());
  unsigned long long previous = 0;
  for (size_t i = 0; i < std::min(records.size(), expected.size()); i++) {
    const auto &record = records[i];
    const auto &pass = expected[i];
    expect(pass.kind == record.kind && record.index == pass.index && record.draws == pass.draws &&
               record.geometry == pass.geometry && record.tessellation == pass.tessellation,
           "wrong encoder at %zu: %s %llu.%u with %u draws", i, record.kind, record.seq, record.index, record.draws);
    expect(record.width == width && record.height == height, "wrong size: %ux%u", record.width, record.height);
    expect(pass.index ? record.seq == previous : record.seq > previous,
           "encoder %zu: buffer %llu after %llu, expected index %u", i, record.seq, previous, pass.index);
    if (pass.kind == "present")
      expect(record.seq == previous + 1, "presentation did not follow the back buffer submission");
    previous = record.seq;
  }
}
