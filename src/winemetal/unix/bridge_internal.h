#ifndef __MULLION_BRIDGE_INTERNAL_H
#define __MULLION_BRIDGE_INTERNAL_H

#include <mach/mach.h>
#import <Metal/Metal.h>

#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "../airconv_thunks.h"
#include "render_pass_descriptor.h"

typedef int NTSTATUS;
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL 0xC0000001

// Generate native implementation prototypes for every call in the single schema.
#define MB_R(name, ret, params) ret unix_##name(WMT_MAP(WMT_DECL_, WMT_COMMA, params));
#define MB_D(name, params)      void unix_##name(WMT_MAP(WMT_DECL_, WMT_COMMA, params));
#define MB_X(name)              NTSTATUS _##name(void *obj);
#define MB_T(name)              NTSTATUS thunk_##name(void *obj);
WMT_EXPAND_CALLS
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T

#ifndef MULLION_NATIVE
NTSTATUS thunk32_SM50Compile(void *obj);
NTSTATUS thunk32_SM50CompileGeometryPipelineVertex(void *obj);
NTSTATUS thunk32_SM50CompileGeometryPipelineGeometry(void *obj);
NTSTATUS thunk32_SM50CompileTessellationPipelineHull(void *obj);
NTSTATUS thunk32_SM50CompileTessellationPipelineDomain(void *obj);
#endif

id<MTLLogState> shader_log_state(id<MTLDevice> device);
id<MTLLibrary> wmt_new_library_with_source(id<MTLDevice> device, NSString *source, NSError **error) NS_RETURNS_RETAINED;

static inline MTLPixelFormat
to_metal_pixel_format(enum WMTPixelFormat format) {
  return (MTLPixelFormat)ORIGINAL_FORMAT(format);
}

void execute_on_main(dispatch_block_t block);
void fill_texture_descriptor(MTLTextureDescriptor *desc, struct WMTTextureInfo *info);
void extract_texture_descriptor(id<MTLTexture> desc, struct WMTTextureInfo *info);
id<MTL4Compiler> device_compiler(id<MTLDevice> device) API_AVAILABLE(macos(26.0));
struct WMTRenderAttachments
fill_render_pass(id descriptor, const struct WMTRenderPassInfo *info, struct WMTRenderAttachments old);
id<MTL4CommandBuffer> scaling_commands(obj_handle_t cmdbuf, const obj_handle_t *textures, unsigned count)
    API_AVAILABLE(macos(26.0));
bool get_vm_statistics(vm_statistics64_data_t *stats);
NSString *resolve_cache_dir(NSString *path, bool path_is_file);

#endif
