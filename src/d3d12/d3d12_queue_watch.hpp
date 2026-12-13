#pragma once

#include <charconv>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <string_view>

namespace mullion {

// Zero keeps the warning without removing the device. Never pass INFINITE
// (0xffffffff ms) to a Windows timed wait, even for an invalid setting.
[[nodiscard]] inline std::chrono::milliseconds
GpuTimeout(std::string_view setting, bool disabled) {
  if (disabled || setting.empty())
    return {};
  uint32_t ms = 0;
  const auto end = setting.data() + setting.size();
  const auto [ptr, error] = std::from_chars(setting.data(), end, ms);
  if (error != std::errc{} || ptr != end || ms == UINT32_MAX)
    return {};
  return std::chrono::milliseconds(ms);
}

// Watch one committed buffer. The queue lock protects the sequence number across
// sleeps. A wakeup is neither progress nor a timeout until we check both again.
template <typename Clock = std::chrono::steady_clock>
[[nodiscard]] bool
GpuWaitExpired(
    std::chrono::milliseconds warning, std::chrono::milliseconds timeout, std::predicate auto changed,
    std::invocable<std::chrono::milliseconds> auto wait, std::invocable auto report, std::predicate auto pending
) {
  using namespace std::chrono;
  const auto start = Clock::now();
  auto elapsed = [&](milliseconds delay) {
    const auto deadline = start + delay;
    while (!changed()) {
      const auto left = ceil<milliseconds>(deadline - Clock::now());
      if (left <= milliseconds::zero())
        return true;
      wait(left);
    }
    return false;
  };
  if (timeout == milliseconds::zero() || warning < timeout) {
    if (!elapsed(warning))
      return false;
    report();
  }
  // Reading Metal's status can drop the queue lock. Recheck the sequence
  // afterwards, even when Metal had not yet reported completion.
  return timeout > milliseconds::zero() && elapsed(timeout) && pending() && !changed();
}

} // namespace mullion
