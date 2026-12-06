// contract: env::isSteamClientExeName identifies Steam's own client executables case-insensitively regardless of
// directory separator, without matching games launched under Steam directories or unrelated executables.
#include "util_env.hpp"
#include <cstdio>

namespace {
unsigned failures = 0;

void
check(std::wstring_view path, bool expected) {
  bool got = mullion::env::isSteamClientExeName(path);
  if (got != expected) {
    std::printf("failed: expected %d, got %d\n", int(expected), int(got));
    failures++;
  }
}
} // namespace

int
main() {
  // All five Steam client executables (bare, mixed-case, Windows/Unix/mixed paths).
  check(L"steam.exe", true);
  check(L"STEAM.EXE", true);
  check(L"C:\\Program Files (x86)\\Steam\\steam.exe", true);
  check(L"C:\\Program Files (x86)\\Steam\\bin\\cef\\cef.win7x64\\SteamWebHelper.exe", true);
  check(L"Z:/home/user/.steam/steamservice.exe", true);
  check(L"C:\\Steam/GameOverlayUI.EXE", true);
  check(L"C:\\Steam\\steamerrorreporter.exe", true);

  // Games under Steam folders and partial/substring matches must not match.
  check(L"", false);
  check(L"C:\\Program Files (x86)\\Steam\\", false);
  check(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Game\\game.exe", false);
  check(L"C:\\steam.exe\\game.exe", false);
  check(L"mysteam.exe", false);
  check(L"steam.exe.bak", false);
  check(L"steam_helper.exe", false);

  std::printf("%s: %u failures\n", failures ? "failed" : "passed", failures);
  return failures != 0;
}
