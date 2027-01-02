#pragma once
#include "mullion_api.hpp"
#include "Metal.hpp"
#include "airconv_public.h"
#include <string>

namespace mullion {

MULLION_API std::string GetVersionDescriptionText(uint32_t ApiVersion, uint32_t FeatureLevel);

// whether the device has Metal 4, which everything here is encoded for: macOS 26 and Apple silicon. no API makes a
// device without it, and the log says so once
MULLION_API bool HasMetal4(WMT::Device device);
MULLION_API bool ShaderValidationEnabled();

// the shader compiler's flags for what this GPU lacks, or MULLION_SHADER_FLAGS when set (a number, 0 for none)
MULLION_API SM50_SHADER_FLAG GPUShaderFlags(WMT::Device device);

// the mesh memory a draw's mesh threadgroups share, 4 GiB on Apple7 and Apple8 GPUs (M1, M2), or 2 KB for each of
// MULLION_MAX_MESH_THREADGROUPS (0: none)
MULLION_API uint64_t MeshBytesPerDraw(WMT::Device device);

// the most threadgroups a mesh grid of the device may have. Metal tells it only of a pipeline (MTLRenderPipelineState's
// maxTotalThreadgroupsPerMeshGrid), which has the limit its functions declare or, of functions that declare none, the
// device's, whatever else the pipeline is: so this asks a pipeline of one mesh function that outputs nothing. 0 when
// that pipeline cannot be made
MULLION_API uint32_t MeshGridLimit(WMT::Device device);

}; // namespace mullion
