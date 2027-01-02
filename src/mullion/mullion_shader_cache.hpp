#pragma once
#include "mullion_api.hpp"
#include "Metal.hpp"
#include "thread.hpp"
#include "airconv_public.h"
#include "log/log.hpp"
#include "mullion_format.hpp"
#include "sha1/sha1_util.hpp"
#include "util_svector.hpp"
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mullion {

constexpr int kMullionShaderCacheVersion = AIRCONV_VERSION;

class SM50ShaderBitcode {
  sm50_bitcode_t code_{};

public:
  SM50ShaderBitcode() = default;
  SM50ShaderBitcode(const SM50ShaderBitcode &) = delete;
  SM50ShaderBitcode &operator=(const SM50ShaderBitcode &) = delete;
  ~SM50ShaderBitcode() {
    if (code_)
      SM50DestroyBitcode(code_);
  }

  sm50_bitcode_t *operator&() { return &code_; }

  WMT::Reference<WMT::DispatchData> take() {
    return DispatchData_takeBitcode(uint64_t(std::exchange(code_, {})));
  }
};

class SM50Error {
  sm50_error_t sm50_error_{};

public:
  SM50Error() = default;
  SM50Error(const SM50Error &) = delete;
  SM50Error &operator=(const SM50Error &) = delete;
  ~SM50Error() {
    if (sm50_error_)
      SM50FreeError(sm50_error_);
  }

  sm50_error_t *operator&() { return &sm50_error_; }
  operator sm50_error_t() { return sm50_error_; }
};

// the library that `convert`, a call of one of SM50Compile's, makes of the function `name`; null when it cannot
template <typename Convert>
WMT::Reference<WMT::DispatchData>
ConvertLibrary(const char *name, Convert &&convert) {
  SM50ShaderBitcode bitcode;
  SM50Error error;
  if (!convert(&bitcode, &error))
    return bitcode.take();
  ERR("Failed to compile ", name, ": ", SM50GetErrorMessageString(error));
  return {};
}

// the function `name` of a converted library; null when Metal does not load it
MULLION_API WMT::Reference<WMT::Function> LoadFunction(WMT::Device device, WMT::DispatchData library, const char *name);

// a shader without SV_Depth can still write the rasterizer's clamped depth (dxbc_converter.cpp)
inline bool
PixelShaderMayWriteDepth(
    const MTL_PIXEL_SHADER_REFLECTION &shader, bool conservative, bool diamond_lines, bool cull_depth = false
) {
  return shader.DepthOutput || conservative || diamond_lines || cull_depth;
}

// Metal drops the texture and typed buffer stores of a shader with early tests at more than one sample. they change
// nothing without a depth or stencil test (`tested`), unless samples go later, which an occlusion query would no longer
// count: SM50_PIXEL_TESTS_LATE_FOR_STORES
inline bool
PixelShaderTestsLate(
    const MTL_PIXEL_SHADER_REFLECTION &shader, uint32_t samples, bool tested, bool alpha_to_coverage,
    uint32_t sample_mask
) {
  return shader.EarlyTests && samples > 1 && !tested && !shader.Discards && !shader.HasCoverageOutput &&
         !alpha_to_coverage && !(~sample_mask & ((1ull << samples) - 1));
}

// what turns alpha into coverage: nothing where the state does not ask, or where the pixel shader outputs its own
// coverage (D3D11.3 17.18), and the pixel shader where render target 0 is an integer's, which Metal takes none with
enum class AlphaToCoverage { Off, Metal, PixelShader };

inline AlphaToCoverage
ChooseAlphaToCoverage(bool asked, const MTL_PIXEL_SHADER_REFLECTION &shader, WMTPixelFormat target) {
  if (!asked || shader.HasCoverageOutput)
    return AlphaToCoverage::Off;
  return IsIntegerFormat(WMTPixelFormat(ORIGINAL_FORMAT(target))) ? AlphaToCoverage::PixelShader : AlphaToCoverage::Metal;
}

inline auto
PixelShaderOutputFormats(
    const MTL_PIXEL_SHADER_REFLECTION &shader, std::span<const WMTPixelFormat> formats, bool dual
) {
  // hints name the 32-bit output register types (D3D11.3 7.6, 16.6), so equal types share a variant
  static_assert(WMTPixelFormatR32Float <= UINT8_MAX && WMTPixelFormatR32Sint <= UINT8_MAX &&
                WMTPixelFormatR32Uint <= UINT8_MAX);
  std::array<uint32_t, std::size(SM50_PIXEL_SHADER_STATE{}.pixel_formats)> outputs{};
  for (uint32_t reg = 0; reg < outputs.size(); reg++) {
    auto slot = dual ? 0 : reg;
    if (!(shader.ValidRenderTargets & (1u << reg)) || (dual && reg > 1) || slot >= formats.size() ||
        formats[slot] == WMTPixelFormatInvalid)
      continue;
    auto format = WMTPixelFormat(ORIGINAL_FORMAT(formats[slot]));
    bool integer = IsIntegerFormat(format);
    bool unsigned_output = integer && MTLGetUnsignedIntegerFormat(format) == format;
    if (bool(shader.UintRenderTargets & (1u << reg)) != unsigned_output ||
        bool(shader.SintRenderTargets & (1u << reg)) != (integer && !unsigned_output))
      outputs[reg] =
          integer ? (unsigned_output ? WMTPixelFormatR32Uint : WMTPixelFormatR32Sint) : WMTPixelFormatR32Float;
    auto channels = RenderTargetChannels(formats[slot]);
    if (channels != RenderTargetChannels(format)) {
      outputs[reg] |= SM50_PIXEL_FORMAT_CHANNELS;
      for (uint32_t i = 0; i < channels.size(); i++)
        outputs[reg] |= i << (8 + 2 * channels[i]);
    }
  }
  return outputs;
}

// where a program's caches are, in the user's cache directory when relative (the bridge's resolve_cache_dir): none
// with MULLION_SHADER_CACHE=0
MULLION_API std::string ShaderCacheDirectory();

// what SM50Initialize reports of a shader, which a pipeline reads before any of its functions is converted
struct ShaderReflection {
  MTL_SHADER_REFLECTION reflection{};
  // its constant buffers' arguments, then its other arguments (SM50GetArgumentsInfo)
  std::vector<MTL_SM50_SHADER_ARGUMENT> arguments;
};

// that of the shader SM50Initialize made, which reported `reflection`
MULLION_API ShaderReflection ReadShaderReflection(sm50_shader_t shader, const MTL_SHADER_REFLECTION &reflection);

class ShaderCache {
public:
  static MULLION_API ShaderCache &getInstance();

  // the store's writer and reader, null without a store (MULLION_SHADER_CACHE=0). any thread may use them at any
  // time: the bridge's reader gives each lookup a connection of its own, and its writer queues what it is given and
  // writes it in that order on a thread of its own
  WMT::CacheWriter
  getWriter() {
    return scache_writer_;
  }

  WMT::CacheReader
  getReader() {
    return scache_reader_;
  }

  struct Function {
    WMT::Reference<WMT::DispatchData> library;
    WMT::Reference<WMT::Function> function;
  };

  // the function `name` of the library stored under `key`, or where none that loads is, of the one `convert` makes
  // (ConvertLibrary), which is then stored
  template <typename Key, typename Convert>
  Function
  getFunction(WMT::Device device, const Key &key, const char *name, Convert &&convert) {
    Function made;
    if (auto reader = getReader())
      if ((made.library = reader.get(key)) && (made.function = LoadFunction(device, made.library, name)))
        return made;
    if (!(made.library = convert()) || !(made.function = LoadFunction(device, made.library, name)))
      return {};
    if (auto writer = getWriter())
      writer.set(key, made.library);
    return made;
  }

  // the reflection of the shader with this SHA-1, as an earlier pipeline or an earlier process stored it: with it and
  // the shader's converted functions, a pipeline is made without its bytecode being parsed at all. false when there
  // is none, and when what is stored is not a whole record. it is kept in the cache's table, which belongs to one
  // AIRCONV_VERSION: a change to what SM50Initialize reports raises that version
  MULLION_API bool getReflection(const Sha1Digest &shader, ShaderReflection &reflection);
  MULLION_API void setReflection(const Sha1Digest &shader, const ShaderReflection &reflection);

  // a D3D12 pipeline is made into a few Metal pipelines at most, which can be in as many files
  static constexpr size_t kMaxArchivedIn = WMTArchiveFileLimit;
  using ArchiveFiles = small_vector<uint64_t, 1>;
  // the archive files for this pipeline key, oldest first
  MULLION_API ArchiveFiles archivedIn(const Sha1Digest &pipeline);
  // consumes the scratch keys of one file
  MULLION_API void setArchived(std::span<Sha1Digest> pipelines, uint64_t file);

  ShaderCache();
  ShaderCache(const ShaderCache &copy) = delete;

private:
  // those read or stored in this process
  mullion::shared_mutex reflections_mutex_;
  std::unordered_map<Sha1Digest, ShaderReflection> reflections_;
  mullion::shared_mutex archived_mutex_;
  std::unordered_map<Sha1Digest, ArchiveFiles> archived_;
  mullion::mutex archive_writes_;

  WMT::Reference<WMT::CacheWriter> scache_writer_;
  WMT::Reference<WMT::CacheReader> scache_reader_;
};

} // namespace mullion
