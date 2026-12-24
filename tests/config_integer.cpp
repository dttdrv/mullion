// An invalid integer leaves the caller's fallback intact. Both signed limits
// are valid options.
#include "config/config.hpp"
#include "log/log.hpp"
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>

mullion::Logger mullion::Logger::s_instance("config_integer.log");

int main() {
  constexpr int32_t fallback = 60;
  constexpr struct {
    const char *text;
    int32_t expected;
  } cases[] = {
      {"", fallback},
      {"-", fallback},
      {"+1", fallback},
      {"3x", fallback},
      {"0", 0},
      {"-0", 0},
      {"-4", -4},
      {"0120", 120},
      {"2147483647", INT32_MAX},
      {"-2147483648", INT32_MIN},
      {"2147483648", fallback},
      {"-2147483649", fallback},
      {"4294967297", fallback},
  };

  int failed = 0;
  for (auto [text, expected] : cases) {
    mullion::Config config(
        std::unordered_map<std::string, std::string>{{"count", text}});
    auto value = config.getOption<int32_t>("count", fallback);
    if (value != expected) {
      std::printf("failed for '%s', got %d instead of %d\n", text, int(value),
                  int(expected));
      ++failed;
    }
  }
  return failed != 0;
}
