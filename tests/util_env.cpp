#include "util_env.hpp"
#include <iostream>

int main() {
  for (const auto &name : {"game.exe", "game.EXE", "game.eXe"}) {
    if (mullion::env::matchFileExtension(name, "exe") != 4) {
      std::cerr << "failed: executable extension was not recognized: " << name << '\n';
      return 1;
    }
  }
  for (const auto &name : {"game", "game.", "game.e", "game.ex", "game.exe.bak", "game.executed"}) {
    if (mullion::env::matchFileExtension(name, "exe") != std::string::npos) {
      std::cerr << "failed: incomplete or different extension was accepted: " << name << '\n';
      return 1;
    }
  }
  std::cout << "passed: 9 executable extension cases\n";
}
