// a shader converted to AIR, and what Apple's verifier (the Metal toolchain's metal-opt) says of it: the host tests'
// way to check a conversion without a GPU
#pragma once
#include "airconv_public.h"
#include "scratch.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

// the module's bitcode, out of the library its bitcode wrapper (0x0B17C0DE: magic, version, offset, size, cputype)
// places it in; empty when the kernel does not convert
inline std::string
convert(const std::vector<uint8_t> &bytecode, SM50_SHADER_METAL_VERSION version, std::string &message) {
  sm50_shader_t shader = nullptr;
  sm50_error_t error = nullptr;
  char text[512] = "";
  std::string library;
  if (SM50Initialize(bytecode.data(), bytecode.size(), &shader, nullptr, &error)) {
    SM50GetErrorMessage(error, text, sizeof(text));
    SM50FreeError(error);
    message = std::string("does not parse: ") + text;
    return "";
  }
  SM50_SHADER_COMMON_DATA data{};
  data.type = SM50_SHADER_COMMON;
  data.metal_version = version;
  sm50_bitcode_t bitcode = nullptr;
  if (!SM50Compile(shader, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data, "kernel", &bitcode, &error)) {
    SM50_COMPILED_BITCODE compiled;
    SM50GetCompiledBitcode(bitcode, &compiled);
    library.assign((const char *)compiled.Data, compiled.Size);
    SM50DestroyBitcode(bitcode);
  } else {
    SM50GetErrorMessage(error, text, sizeof(text));
    SM50FreeError(error);
    message = std::string("does not convert: ") + text;
  }
  SM50Destroy(shader);
  auto wrapper = library.find("\xde\xc0\x17\x0b");
  uint32_t header[5];
  if (wrapper == std::string::npos || wrapper + sizeof(header) > library.size()) {
    if (message.empty())
      message = "converts to a library without a bitcode wrapper";
    return "";
  }
  memcpy(header, library.data() + wrapper, sizeof(header));
  return library.substr(wrapper + header[2], header[3]);
}

// what Apple's verifier says of the module: empty when it takes it
inline std::string
verify(const std::string &module) {
  char path[PATH_MAX];
  int fd = scratch_path(path, "converted") ? mkstemp(path) : -1;
  if (fd < 0)
    return "the module could not be written for the verifier";
  const auto written = write(fd, module.data(), module.size());
  if (close(fd) != 0 || written != ssize_t(module.size())) {
    unlink(path);
    return "the module could not be written for the verifier";
  }
  // xcrun finds the verifier once: asked for each of the kernels, it took most of the test's time on CI's runners
  // (with the SDK xcrun would have given it)
  static const std::string tool = [] {
    auto ask = [](const char *command) {
      std::string found;
      if (FILE *where = popen(command, "r")) {
        char line[1024];
        if (fgets(line, sizeof(line), where))
          found = line;
        pclose(where);
      }
      while (!found.empty() && (found.back() == '\n' || found.back() == '\r'))
        found.pop_back();
      return found;
    };
    std::string found = ask("xcrun -sdk macosx -f metal-opt 2>/dev/null"),
                sdk = ask("xcrun -sdk macosx --show-sdk-path 2>/dev/null");
    if (found.empty() || sdk.empty())
      return std::string("xcrun -sdk macosx metal-opt");
    return "SDKROOT=" + shell_path(sdk) + " " + shell_path(found);
  }();
  std::string said, command = tool + " -S " + shell_path(path) + " -o /dev/null 2>&1";
  FILE *out = popen(command.c_str(), "r");
  char line[512];
  while (out && fgets(line, sizeof(line), out))
    said += line;
  int status = out ? pclose(out) : -1;
  unlink(path);
  if (!status)
    return "";
  // the verifier names the module's file, which is gone
  return said.empty() ? "the verifier did not run (xcrun -sdk macosx metal-opt)" : said.substr(0, said.find('\n'));
}

