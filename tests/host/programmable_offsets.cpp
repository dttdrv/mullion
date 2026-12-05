// contract: SM 6.7's programmable offsets let Sample, SampleLevel, SampleCmpLevel and Load take offsets computed at run
// time (HLSL_SM_6_7_Advanced_Texture_Ops, Programmable Offsets), where earlier models take immediates. the converter
// lowers them for every Metal version: each shader converts, and Apple's verifier takes what it converts to. the values
// they read are tests/d3d12/d3d12_sm67.cpp's. each file named is a pixel shader of that test whose offsets are
// computed, as DXC compiled it
#include "converted.hpp"
#include <fstream>
#include <iterator>

int
main(int argc, char **argv) {
  if (argc < 2) {
    printf("no shaders named\n");
    return 1;
  }
  int failures = 0;
  for (int i = 1; i < argc; i++) {
    std::ifstream file(argv[i], std::ios::binary);
    std::vector<uint8_t> bytecode{std::istreambuf_iterator<char>(file), {}};
    if (bytecode.empty()) {
      printf("%s: cannot be read\n", argv[i]);
      failures++;
      continue;
    }
    for (auto version : {SM50_SHADER_METAL_320, SM50_SHADER_METAL_400}) {
      std::string message, module = convert(bytecode, version, message);
      if (module.empty() || !(message = verify(module)).empty()) {
        printf("%s, Metal %d: %s\n", argv[i], version, message.c_str());
        failures++;
      }
    }
  }
  printf("%s: %d of %d conversions wrong\n", failures ? "failed" : "passed", failures, 2 * (argc - 1));
  return failures != 0;
}
