// contract: SM 6.7's programmable offsets let Sample, SampleLevel, SampleCmpLevel and Load take offsets computed at run
// time (HLSL_SM_6_7_Advanced_Texture_Ops, Programmable Offsets), where earlier models take immediates. the converter
// lowers immediate offsets only, so it must refuse such a shader with an error, for every Metal version, rather than
// read a computed offset as an immediate. each file named is a pixel shader of tests/d3d12/d3d12_sm67.cpp whose
// offsets are computed, as DXC compiled it
#include "airconv_public.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

int
main(int argc, char **argv) {
  int failures = 0;
  for (int i = 1; i < argc; i++) {
    std::ifstream file(argv[i], std::ios::binary);
    std::vector<char> bytecode{std::istreambuf_iterator<char>(file), {}};
    if (bytecode.empty()) {
      printf("%s: cannot be read\n", argv[i]);
      failures++;
      continue;
    }
    for (auto version : {SM50_SHADER_METAL_320, SM50_SHADER_METAL_400}) {
      sm50_shader_t shader = nullptr;
      sm50_error_t error = nullptr;
      char text[512] = "";
      if (SM50Initialize(bytecode.data(), bytecode.size(), &shader, nullptr, &error)) {
        SM50GetErrorMessage(error, text, sizeof(text));
        SM50FreeError(error);
        printf("%s, Metal %d: does not parse: %s\n", argv[i], version, text);
        failures++;
        continue;
      }
      SM50_SHADER_COMMON_DATA data{};
      data.type = SM50_SHADER_COMMON;
      data.metal_version = version;
      sm50_bitcode_t bitcode = nullptr;
      if (!SM50Compile(shader, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data, "main", &bitcode, &error)) {
        SM50DestroyBitcode(bitcode);
        printf("%s, Metal %d: converts, with its computed offsets read as immediates\n", argv[i], version);
        failures++;
      } else {
        SM50GetErrorMessage(error, text, sizeof(text));
        SM50FreeError(error);
        if (!strstr(text, "programmable texel offsets")) {
          printf("%s, Metal %d: fails for another reason: %s\n", argv[i], version, text);
          failures++;
        }
      }
      SM50Destroy(shader);
    }
  }
  if (argc < 2) {
    printf("no shaders named\n");
    return 1;
  }
  printf("%d of %d conversions wrong\n", failures, 2 * (argc - 1));
  return failures != 0;
}
