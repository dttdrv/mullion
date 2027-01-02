#include <assert.h>
#include <stdbool.h>
#include <string.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "metal3_internal.h"
#include "airconv_bvh.h"

static void
wmt3_command_fail(WMT3Encoder *state, NSString *message) {
  state->failed = YES;
  if (!state->owner || state->owner->feedback.error)
    return;
  @autoreleasepool {
    NSError *error = [[NSError alloc] initWithDomain:MTLCommandBufferErrorDomain
                                                code:MTLCommandBufferErrorInternal
                                            userInfo:@{NSLocalizedDescriptionKey : message}];
    [state->owner failWithError:error];
    [error release];
  }
}

static inline bool
stream_goes_on(const WMT3Encoder *state, const struct wmtcmd_base *next) {
  return next && !state->failed && !state->owner->feedback.error;
}

static inline void
resident_allocation(WMT3Encoder *state, id<MTLAllocation> allocation) {
  if (allocation)
    wmt3_buffer_resident(state->owner, allocation);
}

static inline void
transient_allocation(WMT3Encoder *state, id<MTLAllocation> allocation) {
  if (allocation)
    wmt3_buffer_transient(state->owner, allocation);
}

static BOOL
resolve_binding(WMT3Encoder *state, uint64_t address, id<MTLBuffer> *buffer, uint64_t *offset) {
  if (!address) {
    *buffer = nil;
    *offset = 0;
    return YES;
  }
  id<MTLBuffer> resolved = wmt3_buffer_for_address(state, address, offset);
  if (!resolved) {
    wmt3_command_fail(state, @"unresolved GPU address");
    return NO;
  }
  resident_allocation(state, (id<MTLAllocation>)resolved);
  if (state->failed || state->owner->feedback.error)
    return NO;
  *buffer = resolved;
  return YES;
}

static inline BOOL
resolve_required(WMT3Encoder *state, uint64_t address, id<MTLBuffer> *buffer, uint64_t *offset) {
  if (!address) {
    wmt3_command_fail(state, @"required GPU address is zero");
    return NO;
  }
  return resolve_binding(state, address, buffer, offset);
}

static inline bool
shared_raster(const WMT3Encoder *state) {
  return state->owner->bindings.raster == WMTMetal4SharedRaster;
}

static inline MTLSize
metal_size(struct WMTSize size) {
  return MTLSizeMake(size.width, size.height, size.depth);
}

static inline MTLOrigin
metal_origin(struct WMTOrigin origin) {
  return MTLOriginMake(origin.x, origin.y, origin.z);
}

/* Render bindings ------------------------------------------------------- */

static void
bind_render_buffer(
    WMT3Encoder *state, enum WMTRenderStages stage, id<MTLBuffer> buffer, uint64_t offset, unsigned index
) {
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)state->encoder;
  NSUInteger at = buffer ? (NSUInteger)offset : 0;
  bool shared = shared_raster(state);
  switch (stage) {
  case WMTRenderStageVertex:
    [encoder setVertexBuffer:buffer offset:at atIndex:index];
    if (shared)
      [encoder setFragmentBuffer:buffer offset:at atIndex:index];
    break;
  case WMTRenderStageFragment:
    [encoder setFragmentBuffer:buffer offset:at atIndex:index];
    if (shared)
      [encoder setVertexBuffer:buffer offset:at atIndex:index];
    break;
  case WMTRenderStageMesh:
    [encoder setMeshBuffer:buffer offset:at atIndex:index];
    break;
  case WMTRenderStageObject:
    [encoder setObjectBuffer:buffer offset:at atIndex:index];
    break;
  case WMTRenderStageTile:
    [encoder setTileBuffer:buffer offset:at atIndex:index];
    break;
  default:
    wmt3_command_fail(state, @"invalid render buffer stage");
    break;
  }
}

static void
render_set_buffer(WMT3Encoder *state, enum WMTRenderStages stage, obj_handle_t handle, uint64_t offset, unsigned index) {
  id<MTLBuffer> buffer = (id<MTLBuffer>)handle;
  resident_allocation(state, (id<MTLAllocation>)buffer);
  if (state->failed || state->owner->feedback.error)
    return;
  bind_render_buffer(state, stage, buffer, offset, index);
}

static void
render_set_address(WMT3Encoder *state, enum WMTRenderStages stage, uint64_t address, unsigned index) {
  id<MTLBuffer> buffer = nil;
  uint64_t offset = 0;
  if (!resolve_binding(state, address, &buffer, &offset))
    return;
  bind_render_buffer(state, stage, buffer, offset, index);
}

static void
render_set_required_address(WMT3Encoder *state, enum WMTRenderStages stage, uint64_t address, unsigned index) {
  id<MTLBuffer> buffer = nil;
  uint64_t offset = 0;
  if (!resolve_required(state, address, &buffer, &offset))
    return;
  bind_render_buffer(state, stage, buffer, offset, index);
}

static void
render_set_bytes(WMT3Encoder *state, enum WMTRenderStages stage, const void *bytes, uint64_t length, unsigned index) {
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)state->encoder;
  NSUInteger size = (NSUInteger)length;
  bool shared = shared_raster(state);
  switch (stage) {
  case WMTRenderStageVertex:
    [encoder setVertexBytes:bytes length:size atIndex:index];
    if (shared)
      [encoder setFragmentBytes:bytes length:size atIndex:index];
    break;
  case WMTRenderStageFragment:
    [encoder setFragmentBytes:bytes length:size atIndex:index];
    if (shared)
      [encoder setVertexBytes:bytes length:size atIndex:index];
    break;
  case WMTRenderStageMesh:
    [encoder setMeshBytes:bytes length:size atIndex:index];
    break;
  case WMTRenderStageObject:
    [encoder setObjectBytes:bytes length:size atIndex:index];
    break;
  case WMTRenderStageTile:
    [encoder setTileBytes:bytes length:size atIndex:index];
    break;
  default:
    wmt3_command_fail(state, @"invalid render bytes stage");
    break;
  }
}

static void
render_set_texture(WMT3Encoder *state, enum WMTRenderStages stage, obj_handle_t handle, unsigned index) {
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)state->encoder;
  id<MTLTexture> texture = (id<MTLTexture>)handle;
  resident_allocation(state, (id<MTLAllocation>)texture);
  if (state->failed || state->owner->feedback.error)
    return;
  bool shared = shared_raster(state);
  switch (stage) {
  case WMTRenderStageVertex:
    [encoder setVertexTexture:texture atIndex:index];
    if (shared)
      [encoder setFragmentTexture:texture atIndex:index];
    break;
  case WMTRenderStageFragment:
    [encoder setFragmentTexture:texture atIndex:index];
    if (shared)
      [encoder setVertexTexture:texture atIndex:index];
    break;
  case WMTRenderStageMesh:
    [encoder setMeshTexture:texture atIndex:index];
    break;
  case WMTRenderStageObject:
    [encoder setObjectTexture:texture atIndex:index];
    break;
  case WMTRenderStageTile:
    [encoder setTileTexture:texture atIndex:index];
    break;
  default:
    wmt3_command_fail(state, @"invalid render texture stage");
    break;
  }
}

static void
render_use_resource(WMT3Encoder *state, obj_handle_t resource, enum WMTResourceUsage usage, enum WMTRenderStages stages) {
  id<MTLResource> value = (id<MTLResource>)resource;
  if (value)
    wmt3_use_resource(state, value, usage, stages);
}

static void
compute_use_resource(WMT3Encoder *state, obj_handle_t resource, enum WMTResourceUsage usage) {
  id<MTLResource> value = (id<MTLResource>)resource;
  if (value)
    wmt3_use_resource(state, value, usage, (enum WMTRenderStages)0);
}

/* Mesh and tessellation draws ------------------------------------------- */

enum MeshOrigin { GeometryOrigin, PackedOrigin, TessellationOrigin, DispatchOrigin };

static inline MTLSize
tessellation_grid(uint32_t groups, uint32_t instances, uint32_t parts) {
  return parts > 1 ? MTLSizeMake(parts, groups, instances) : MTLSizeMake(groups, instances, parts);
}

static void
draw_mesh_indirect(WMT3Encoder *state, id<MTLBuffer> buffer, uint64_t offset, MTLSize object, MTLSize mesh) {
  if (!buffer) {
    wmt3_command_fail(state, @"missing indirect mesh draw buffer");
    return;
  }
  resident_allocation(state, (id<MTLAllocation>)buffer);
  if (state->failed || state->owner->feedback.error)
    return;
  [(id<MTLRenderCommandEncoder>)state->encoder
      drawMeshThreadgroupsWithIndirectBuffer:buffer
                          indirectBufferOffset:(NSUInteger)offset
                   threadsPerObjectThreadgroup:object
                     threadsPerMeshThreadgroup:mesh];
}

static void
draw_mesh_parts(
    WMT3Encoder *state, MTLSize size, uint64_t max, MTLSize object, MTLSize mesh, enum WMTRenderStages stage,
    enum MeshOrigin kind, const uint32_t *raster_scale
) {
  if (!size.width || !size.height || !size.depth)
    return;
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)state->encoder;
  if (kind == TessellationOrigin && !max) {
    [encoder drawMeshThreadgroups:size threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
    return;
  }
  MTLSize step = size;
  if (max) {
    if (size.width > max)
      step = MTLSizeMake(max, 1, 1);
    else if (size.width * size.height > max)
      step = MTLSizeMake(size.width, max / size.width, 1);
    else if (size.width * size.height * size.depth > max)
      step.depth = max / (size.width * size.height);
  }
  uint32_t scale[SM50_RASTER_SCALE_WORDS];
  if (kind == DispatchOrigin) {
    // an amplification shader has an object grid. a mesh grid that fits also keeps its existing origin.
    if (step.width == size.width && step.height == size.height && step.depth == size.depth) {
      [encoder drawMeshThreadgroups:size threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
      return;
    }
    if (!raster_scale) {
      wmt3_command_fail(state, @"missing raster scale for mesh draw");
      return;
    }
    memcpy(scale, raster_scale, sizeof(scale));
  }
  for (uint64_t z = 0; z < size.depth; z += step.depth)
    for (uint64_t y = 0; y < size.height; y += step.height)
      for (uint64_t x = 0; x < size.width; x += step.width) {
        const uint32_t origin[3] = {
            (uint32_t)x, kind == PackedOrigin ? SM50_PACKED_INSTANCE_ORIGIN : (uint32_t)y, (uint32_t)z};
        if (kind == DispatchOrigin) {
          memcpy(scale + SM50_RASTER_SCALE_MESH_ORIGIN, origin, sizeof(origin));
          render_set_bytes(state, stage, scale, sizeof(scale), SM50_BINDING_INDEX_RASTER_SCALE);
        } else {
          render_set_bytes(
              state, stage, origin, (kind == TessellationOrigin ? 3 : 2) * sizeof(uint32_t),
              SM50_BINDING_INDEX_DRAW_ORIGIN
          );
        }
        MTLSize grid = MTLSizeMake(
            MIN(step.width, size.width - x), MIN(step.height, size.height - y), MIN(step.depth, size.depth - z)
        );
        [encoder drawMeshThreadgroups:grid threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
        if (state->failed || state->owner->feedback.error)
          return;
      }
  if (kind == DispatchOrigin)
    render_set_bytes(state, stage, raster_scale, sizeof(scale), SM50_BINDING_INDEX_RASTER_SCALE);
}

static void
draw_geometry_parts(
    WMT3Encoder *state, uint32_t warps, uint32_t instances, uint32_t threads, uint32_t max, enum WMTRenderStages stage,
    uint32_t mesh_threads, bool pack_instances
) {
  const bool mesh_only = stage == WMTRenderStageMesh;
  const MTLSize object = MTLSizeMake(mesh_only ? 1 : threads, 1, 1),
                mesh = MTLSizeMake(mesh_only ? threads : MAX(mesh_threads, 1), 1, 1);
  draw_mesh_parts(
      state, MTLSizeMake(warps, instances, 1), max, object, mesh, stage,
      pack_instances ? PackedOrigin : GeometryOrigin, NULL
  );
}

static void
draw_geometry_indirect_parts(
    WMT3Encoder *state, obj_handle_t args_handle, uint64_t grids, uint64_t origins, uint32_t parts, uint32_t threads,
    uint32_t mesh_threads
) {
  id<MTLBuffer> args = (id<MTLBuffer>)args_handle;
  if (!args) {
    if (parts)
      wmt3_command_fail(state, @"missing geometry dispatch arguments");
    return;
  }
  resident_allocation(state, (id<MTLAllocation>)args);
  for (uint32_t i = 0; i < parts; i++) {
    if (state->failed || state->owner->feedback.error)
      return;
    bind_render_buffer(state, WMTRenderStageObject, args, origins + 8 * i, SM50_BINDING_INDEX_DRAW_ORIGIN);
    draw_mesh_indirect(
        state, args, grids + 12 * i, MTLSizeMake(threads, 1, 1), MTLSizeMake(MAX(mesh_threads, 1), 1, 1)
    );
  }
}

static inline bool
render_command_needs_pipeline(enum WMTRenderCommandType type) {
  return (type >= WMTRenderCommandDraw && type <= WMTRenderCommandDrawMeshThreadgroupsIndirect) ||
         (type >= WMTRenderCommandMullionGeometryDraw && type <= WMTRenderCommandMullionGeometryDrawIndexedIndirect) ||
         type == WMTRenderCommandMullionMeshDraw ||
         (type >= WMTRenderCommandMullionTessellationMeshDraw && type <= WMTRenderCommandExecuteCommandsInBuffer) ||
         type == WMTRenderCommandExecuteCommandsInBufferIndirect || type == WMTRenderCommandMullionTessellationResolved ||
         type == WMTRenderCommandMullionMeshResolved;
}

/* Render stream --------------------------------------------------------- */

static void
read_render_commands(WMT3Encoder *state, const struct wmtcmd_base *next) {
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)state->encoder;
  enum Pipeline { Ready, Missing } pipeline = Ready;
  bool has_rs = false;
  struct wmtcmd_render_setrasterizerstate last_rs = {0};
  for (; stream_goes_on(state, next); next = next->next.ptr) {
    enum WMTRenderCommandType type = next->type;
    if (pipeline != Ready && (render_command_needs_pipeline(type) || type == WMTRenderCommandDrawWithAddresses)) {
      if (pipeline == Missing && type != WMTRenderCommandDrawWithAddresses)
        continue;
    }
    if (pipeline == Ready && type != WMTRenderCommandDispatchThreadsPerTile &&
        (render_command_needs_pipeline(type) || type == WMTRenderCommandDrawWithAddresses))
      state->render_drawn = YES;
    switch (type) {
    default:
      assert(false && "unhandled render command type");
      wmt3_command_fail(state, @"unhandled render command type");
      break;
    case WMTRenderCommandNop:
      break;
    case WMTRenderCommandSetLabel:
      encoder.label = (NSString *)((const struct wmtcmd_render_setlabel *)next)->label;
      break;
    case WMTRenderCommandUseResource: {
      const struct wmtcmd_render_useresource *body = (const void *)next;
      render_use_resource(state, body->resource, body->usage, body->stages);
      break;
    }
    case WMTRenderCommandSetFragmentScratch: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      id<MTLBuffer> buffer = (id<MTLBuffer>)body->buffer;
      transient_allocation(state, (id<MTLAllocation>)buffer);
      if (!state->failed && !state->owner->feedback.error)
        bind_render_buffer(state, WMTRenderStageFragment, buffer, buffer ? body->offset : 0, body->index);
      break;
    }
    case WMTRenderCommandSetFragmentBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      render_set_buffer(state, WMTRenderStageFragment, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      render_set_buffer(state, WMTRenderStageVertex, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      render_set_buffer(state, WMTRenderStageMesh, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      render_set_buffer(state, WMTRenderStageObject, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetAddresses:
    case WMTRenderCommandDrawWithAddresses: {
      const struct wmtcmd_render_setaddresses *moves = (const void *)next;
      if (moves->count > 2) {
        wmt3_command_fail(state, @"too many render address moves");
        break;
      }
      for (unsigned i = 0; i < moves->count; i++) {
        render_set_address(state, moves->slots[i].stage, moves->addresses[i], moves->slots[i].index);
        if (state->failed || state->owner->feedback.error)
          break;
      }
      if (type == WMTRenderCommandDrawWithAddresses && pipeline == Ready && !state->failed &&
          !state->owner->feedback.error) {
        const struct WMTDirectDraw *draw = (const struct WMTDirectDraw *)(moves + 1);
        [encoder drawPrimitives:(MTLPrimitiveType)moves->primitive_type
                    vertexStart:draw->vertex_start
                    vertexCount:draw->vertex_count
                  instanceCount:draw->instance_count
                   baseInstance:draw->base_instance];
      }
      break;
    }
    case WMTRenderCommandSetFragmentBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      render_set_bytes(state, WMTRenderStageFragment, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      render_set_bytes(state, WMTRenderStageVertex, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      render_set_bytes(state, WMTRenderStageMesh, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      const struct wmtcmd_render_settexture *body = (const void *)next;
      render_set_texture(state, WMTRenderStageFragment, body->texture, body->index);
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      const struct wmtcmd_render_setrasterizerstate *body = (const void *)next;
      if (!has_rs || body->fill_mode != last_rs.fill_mode)
        [encoder setTriangleFillMode:(MTLTriangleFillMode)body->fill_mode];
      if (!has_rs || body->cull_mode != last_rs.cull_mode)
        [encoder setCullMode:(MTLCullMode)body->cull_mode];
      if (!has_rs || body->depth_clip_mode != last_rs.depth_clip_mode)
        [encoder setDepthClipMode:(MTLDepthClipMode)body->depth_clip_mode];
      if (!has_rs || body->depth_bias != last_rs.depth_bias || body->scole_scale != last_rs.scole_scale ||
          body->depth_bias_clamp != last_rs.depth_bias_clamp)
        [encoder setDepthBias:body->depth_bias slopeScale:body->scole_scale clamp:body->depth_bias_clamp];
      if (!has_rs || body->winding != last_rs.winding)
        [encoder setFrontFacingWinding:(MTLWinding)body->winding];
      last_rs = *body;
      has_rs = true;
      break;
    }
    case WMTRenderCommandSetViewports: {
      const struct wmtcmd_render_setviewports *body = (const void *)next;
      [encoder setViewports:(const MTLViewport *)body->viewports.ptr count:(NSUInteger)body->viewport_count];
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      const struct wmtcmd_render_setscissorrects *body = (const void *)next;
      [encoder setScissorRects:(const MTLScissorRect *)body->scissor_rects.ptr count:(NSUInteger)body->rect_count];
      break;
    }
    case WMTRenderCommandSetPSO:
    case WMTRenderCommandSetLocalPSO: {
      const struct wmtcmd_render_setpso *body = (const void *)next;
      obj_handle_t selected = WMTReadPipeline(&body->pso);
      pipeline = selected ? Ready : Missing;
      if (selected) {
        if (type == WMTRenderCommandSetLocalPSO)
          resident_allocation(state, (id<MTLAllocation>)selected);
        if (!state->failed && !state->owner->feedback.error)
          [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)selected];
      }
      break;
    }
    case WMTRenderCommandSetDSSO: {
      const struct wmtcmd_render_setdsso *body = (const void *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->dsso];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthStencilState: {
      const struct wmtcmd_render_setdepthstencilstate *body = (const void *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->depth_stencil_state];
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      const struct wmtcmd_render_setblendcolor *body = (const void *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetBlendFactor: {
      const struct wmtcmd_render_setblendcolor *body = (const void *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      break;
    }
    case WMTRenderCommandSetStencilRef: {
      const struct wmtcmd_render_setstencilref *body = (const void *)next;
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthTestBounds: {
      const struct wmtcmd_render_setdepthtestbounds *body = (const void *)next;
      if (@available(macOS 26.0, *))
        [encoder setDepthTestMinBound:body->min maxBound:body->max];
      else
        wmt3_command_fail(state, @"depth bounds test requires Metal 4 and macOS 26");
      break;
    }
    case WMTRenderCommandSetVisibilityMode: {
      const struct wmtcmd_render_setvisibilitymode *body = (const void *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)body->mode offset:(NSUInteger)body->offset];
      break;
    }
    case WMTRenderCommandDraw: {
      const struct wmtcmd_render_draw *body = (const void *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                  vertexStart:body->vertex_start
                  vertexCount:body->vertex_count
                instanceCount:body->instance_count
                 baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      const struct wmtcmd_render_draw_indexed *body = (const void *)next;
      id<MTLBuffer> index_buffer = nil;
      uint64_t index_offset = 0;
      if (body->index_buffer) {
        index_buffer = (id<MTLBuffer>)body->index_buffer;
        index_offset = body->index_buffer_offset;
        resident_allocation(state, (id<MTLAllocation>)index_buffer);
      } else if (!resolve_required(state, body->index_buffer_offset, &index_buffer, &index_offset)) {
        break;
      }
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                          indexCount:body->index_count
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:index_buffer
                   indexBufferOffset:(NSUInteger)index_offset
                       instanceCount:body->instance_count
                          baseVertex:(NSInteger)body->base_vertex
                        baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndirect: {
      const struct wmtcmd_render_draw_indirect *body = (const void *)next;
      id<MTLBuffer> args = nil;
      uint64_t offset = 0;
      if (!resolve_required(state, body->indirect_args_address, &args, &offset))
        break;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
               indirectBuffer:args
         indirectBufferOffset:(NSUInteger)offset];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      const struct wmtcmd_render_draw_indexed_indirect *body = (const void *)next;
      id<MTLBuffer> index_buffer = nil;
      uint64_t index_offset = 0;
      if (body->index_buffer) {
        index_buffer = (id<MTLBuffer>)body->index_buffer;
        index_offset = body->index_buffer_offset;
        resident_allocation(state, (id<MTLAllocation>)index_buffer);
      } else if (!resolve_required(state, body->index_buffer_offset, &index_buffer, &index_offset)) {
        break;
      }
      id<MTLBuffer> args = nil;
      uint64_t args_offset = 0;
      if (!resolve_required(state, body->indirect_args_address, &args, &args_offset))
        break;
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:index_buffer
                   indexBufferOffset:(NSUInteger)index_offset
                      indirectBuffer:args
                indirectBufferOffset:(NSUInteger)args_offset];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroups: {
      const struct wmtcmd_render_draw_meshthreadgroups *body = (const void *)next;
      [encoder drawMeshThreadgroups:metal_size(body->threadgroup_per_grid)
          threadsPerObjectThreadgroup:metal_size(body->object_threadgroup_size)
            threadsPerMeshThreadgroup:metal_size(body->mesh_threadgroup_size)];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroupsIndirect: {
      const struct wmtcmd_render_draw_meshthreadgroups_indirect *body = (const void *)next;
      id<MTLBuffer> args = nil;
      uint64_t offset = 0;
      if (!resolve_required(state, body->indirect_args_address, &args, &offset))
        break;
      draw_mesh_indirect(state, args, offset, metal_size(body->object_threadgroup_size),
                         metal_size(body->mesh_threadgroup_size));
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      const struct wmtcmd_render_memory_barrier *body = (const void *)next;
      MTLBarrierScope scope =
          (MTLBarrierScope)(body->scope & (WMTBarrierScopeBuffers | WMTBarrierScopeTextures | WMTBarrierScopeRenderTargets));
      if (body->scope & WMTBarrierScopeAliases)
        scope = (MTLBarrierScope)(scope | MTLBarrierScopeBuffers | MTLBarrierScopeTextures);
      if (!scope) {
        wmt3_command_fail(state, @"render barrier has no scope");
        break;
      }
      [encoder memoryBarrierWithScope:scope
                          afterStages:(MTLRenderStages)body->stages_after
                         beforeStages:(MTLRenderStages)body->stages_before];
      break;
    }
    case WMTRenderCommandMullionGeometryDraw:
    case WMTRenderCommandMullionMeshDraw: {
      const struct wmtcmd_render_mullion_geometry_draw *body = (const void *)next;
      const bool mesh_only = type == WMTRenderCommandMullionMeshDraw;
      const enum WMTRenderStages stage = mesh_only ? WMTRenderStageMesh : WMTRenderStageObject;
      render_set_required_address(state, stage, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      if (state->failed || state->owner->feedback.error)
        break;
      draw_geometry_parts(
          state, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups, stage,
          body->mesh_threads, !mesh_only && body->pack_instances
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexed: {
      const struct wmtcmd_render_mullion_geometry_draw_indexed *body = (const void *)next;
      render_set_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      render_set_required_address(
          state, WMTRenderStageObject, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      if (state->failed || state->owner->feedback.error)
        break;
      draw_geometry_parts(
          state, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups,
          WMTRenderStageObject, body->mesh_threads, body->pack_instances
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndirect: {
      const struct wmtcmd_render_mullion_geometry_draw_indirect *body = (const void *)next;
      render_set_required_address(
          state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      if (state->failed || state->owner->feedback.error)
        break;
      draw_geometry_indirect_parts(
          state, body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset, body->parts,
          body->vertex_per_warp, body->mesh_threads
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexedIndirect: {
      const struct wmtcmd_render_mullion_geometry_draw_indexed_indirect *body = (const void *)next;
      render_set_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      render_set_required_address(
          state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      if (state->failed || state->owner->feedback.error)
        break;
      draw_geometry_indirect_parts(
          state, body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset, body->parts,
          body->vertex_per_warp, body->mesh_threads
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDraw: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw *body = (const void *)next;
      render_set_required_address(
          state, WMTRenderStageObject, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      if (state->failed || state->owner->feedback.error)
        break;
      draw_mesh_parts(
          state, tessellation_grid(body->patch_per_mesh_instance, body->instance_count, body->parts),
          body->max_object_threadgroups, MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1),
          MTLSizeMake(32, 1, 1), WMTRenderStageObject, TessellationOrigin, NULL
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexed: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed *body = (const void *)next;
      render_set_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      render_set_required_address(
          state, WMTRenderStageObject, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      if (state->failed || state->owner->feedback.error)
        break;
      draw_mesh_parts(
          state, tessellation_grid(body->patch_per_mesh_instance, body->instance_count, body->parts),
          body->max_object_threadgroups, MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1),
          MTLSizeMake(32, 1, 1), WMTRenderStageObject, TessellationOrigin, NULL
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndirect: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect *body = (const void *)next;
      render_set_required_address(
          state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      if (state->failed || state->owner->feedback.error)
        break;
      draw_mesh_indirect(
          state, (id<MTLBuffer>)body->dispatch_args_buffer, body->dispatch_args_offset,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1)
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect *body = (const void *)next;
      render_set_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      render_set_required_address(
          state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      if (state->failed || state->owner->feedback.error)
        break;
      draw_mesh_indirect(
          state, (id<MTLBuffer>)body->dispatch_args_buffer, body->dispatch_args_offset,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1)
      );
      break;
    }
    case WMTRenderCommandMullionMeshResolved: {
      const struct wmtcmd_render_mullion_mesh_resolved *body = (const void *)next;
      const uint32_t *grid = (const uint32_t *)body->grid.ptr;
      if (!grid) {
        wmt3_command_fail(state, @"missing resolved mesh grid");
        break;
      }
      draw_mesh_parts(
          state, MTLSizeMake(grid[0], grid[1], grid[2]), body->max_mesh_threadgroups,
          metal_size(body->object_threadgroup_size), metal_size(body->mesh_threadgroup_size), WMTRenderStageMesh,
          DispatchOrigin, (const uint32_t *)body->raster_scale.ptr
      );
      break;
    }
    case WMTRenderCommandMullionTessellationResolved: {
      const struct wmtcmd_render_mullion_tessellation_resolved *body = (const void *)next;
      const uint32_t *grid = (const uint32_t *)body->grid.ptr;
      if (!grid || !body->threads_per_patch) {
        wmt3_command_fail(state, @"invalid resolved tessellation grid");
        break;
      }
      draw_mesh_parts(
          state, MTLSizeMake(grid[0], grid[1], grid[2]), body->max_object_threadgroups,
          MTLSizeMake(body->threads_per_patch, 32 / body->threads_per_patch, 1), MTLSizeMake(32, 1, 1),
          WMTRenderStageObject, TessellationOrigin, NULL
      );
      break;
    }
    case WMTRenderCommandUpdateFence: {
      const struct wmtcmd_render_fence_op *body = (const void *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      const struct wmtcmd_render_fence_op *body = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetViewport: {
      const struct wmtcmd_render_setviewport *body = (const void *)next;
      MTLViewport viewport = {
          .originX = body->viewport.originX,
          .originY = body->viewport.originY,
          .width = body->viewport.width,
          .height = body->viewport.height,
          .znear = body->viewport.znear,
          .zfar = body->viewport.zfar,
      };
      [encoder setViewport:viewport];
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      const struct wmtcmd_render_setscissorrect *body = (const void *)next;
      MTLScissorRect rect = {
          .x = (NSUInteger)body->scissor_rect.x,
          .y = (NSUInteger)body->scissor_rect.y,
          .width = (NSUInteger)body->scissor_rect.width,
          .height = (NSUInteger)body->scissor_rect.height,
      };
      [encoder setScissorRect:rect];
      break;
    }
    case WMTRenderCommandDispatchThreadsPerTile: {
      const struct wmtcmd_render_dispatch_threads_per_tile *body = (const void *)next;
      [encoder dispatchThreadsPerTile:MTLSizeMake(body->width, body->height, 1)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_render_executecommands *body = (const void *)next;
      id<MTLIndirectCommandBuffer> icb = (id<MTLIndirectCommandBuffer>)body->indirect_command_buffer;
      if (!icb) {
        wmt3_command_fail(state, @"missing indirect command buffer");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)icb);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder executeCommandsInBuffer:icb withRange:NSMakeRange((NSUInteger)body->location, (NSUInteger)body->length)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_render_executecommands_indirect *body = (const void *)next;
      id<MTLIndirectCommandBuffer> icb = (id<MTLIndirectCommandBuffer>)body->indirect_command_buffer;
      id<MTLBuffer> range_buffer = (id<MTLBuffer>)body->indirect_buffer;
      if (!icb || !range_buffer) {
        wmt3_command_fail(state, @"missing indirect command buffer or range buffer");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)icb);
      resident_allocation(state, (id<MTLAllocation>)range_buffer);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder executeCommandsInBuffer:icb
                        indirectBuffer:range_buffer
                  indirectBufferOffset:(NSUInteger)body->indirect_buffer_offset];
      break;
    }
    }
  }
}

/* Compute stream -------------------------------------------------------- */

static MTLBarrierScope
barrier_scope(enum WMTBarrierScope scope) {
  MTLBarrierScope result =
      (MTLBarrierScope)(scope & (WMTBarrierScopeBuffers | WMTBarrierScopeTextures | WMTBarrierScopeRenderTargets));
  if (scope & WMTBarrierScopeAliases)
    result = (MTLBarrierScope)(result | MTLBarrierScopeBuffers | MTLBarrierScopeTextures);
  return result;
}

static inline bool
compute_command_needs_pipeline(enum WMTComputeCommandType type) {
  return type == WMTComputeCommandDispatch || type == WMTComputeCommandDispatchIndirect ||
         type == WMTComputeCommandDispatchThreads || type == WMTComputeCommandExecuteCommandsInBuffer ||
         type == WMTComputeCommandExecuteCommandsInBufferIndirect;
}

static void
read_compute_commands(WMT3Encoder *state, const struct wmtcmd_base *next) {
  id<MTLComputeCommandEncoder> encoder = (id<MTLComputeCommandEncoder>)state->encoder;
  MTLSize threadgroup_size = state->threadgroup;
  bool pipeline_missing = false;
  for (; stream_goes_on(state, next); next = next->next.ptr) {
    enum WMTComputeCommandType type = (enum WMTComputeCommandType)next->type;
    if (pipeline_missing && compute_command_needs_pipeline(type))
      continue;
    switch (type) {
    default:
      assert(false && "unhandled compute command type");
      wmt3_command_fail(state, @"unhandled compute command type");
      break;
    case WMTComputeCommandNop:
      break;
    case WMTComputeCommandDispatch: {
      const struct wmtcmd_compute_dispatch *body = (const void *)next;
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      [encoder dispatchThreadgroups:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      const struct wmtcmd_compute_dispatch *body = (const void *)next;
      [encoder dispatchThreads:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      const struct wmtcmd_compute_dispatch_indirect *body = (const void *)next;
      id<MTLBuffer> args = nil;
      uint64_t offset = 0;
      if (!resolve_required(state, body->indirect_args_address, &args, &offset))
        break;
      [encoder dispatchThreadgroupsWithIndirectBuffer:args
                               indirectBufferOffset:(NSUInteger)offset
                                threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandSetLabel: {
      const struct wmtcmd_compute_setlabel *body = (const void *)next;
      encoder.label = (NSString *)body->label;
      break;
    }
    case WMTComputeCommandSetLocalPSO:
    case WMTComputeCommandSetPSO: {
      const struct wmtcmd_compute_setpso *body = (const void *)next;
      obj_handle_t selected = WMTReadPipeline(&body->pso);
      pipeline_missing = selected == 0;
      if (selected) {
        if (type == WMTComputeCommandSetLocalPSO)
          resident_allocation(state, (id<MTLAllocation>)selected);
        if (!state->failed && !state->owner->feedback.error)
          [encoder setComputePipelineState:(id<MTLComputePipelineState>)selected];
      }
      threadgroup_size = metal_size(body->threadgroup_size);
      state->threadgroup = threadgroup_size;
      break;
    }
    case WMTComputeCommandSetScratch: {
      const struct wmtcmd_compute_setbuffer *body = (const void *)next;
      id<MTLBuffer> buffer = (id<MTLBuffer>)body->buffer;
      transient_allocation(state, (id<MTLAllocation>)buffer);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder setBuffer:buffer offset:(NSUInteger)(buffer ? body->offset : 0) atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetBuffer: {
      const struct wmtcmd_compute_setbuffer *body = (const void *)next;
      id<MTLBuffer> buffer = (id<MTLBuffer>)body->buffer;
      if (buffer) {
        resident_allocation(state, (id<MTLAllocation>)buffer);
        if (state->failed || state->owner->feedback.error)
          break;
      }
      [encoder setBuffer:buffer offset:(NSUInteger)(buffer ? body->offset : 0) atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetAddress: {
      const struct wmtcmd_compute_setaddress *body = (const void *)next;
      id<MTLBuffer> buffer = nil;
      uint64_t offset = 0;
      if (body->address) {
        if (!resolve_required(state, body->address, &buffer, &offset))
          break;
      }
      [encoder setBuffer:buffer offset:(NSUInteger)offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandUseResource: {
      const struct wmtcmd_compute_useresource *body = (const void *)next;
      compute_use_resource(state, body->resource, body->usage);
      break;
    }
    case WMTComputeCommandSetBytes: {
      const struct wmtcmd_compute_setbytes *body = (const void *)next;
      [encoder setBytes:body->bytes.ptr length:(NSUInteger)body->length atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetTexture: {
      const struct wmtcmd_compute_settexture *body = (const void *)next;
      id<MTLTexture> texture = (id<MTLTexture>)body->texture;
      resident_allocation(state, (id<MTLAllocation>)texture);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder setTexture:texture atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetVisibleFunctionTable: {
      const struct wmtcmd_compute_setvisiblefunctiontable *body = (const void *)next;
      id<MTLVisibleFunctionTable> table = (id<MTLVisibleFunctionTable>)body->table;
      resident_allocation(state, (id<MTLAllocation>)table);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder setVisibleFunctionTable:table atBufferIndex:body->index];
      break;
    }
    case WMTComputeCommandUpdateFence: {
      const struct wmtcmd_compute_fence_op *body = (const void *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      state->overlaps = YES;
      break;
    }
    case WMTComputeCommandWaitForFence: {
      const struct wmtcmd_compute_fence_op *body = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTComputeCommandMemoryBarrier: {
      const struct wmtcmd_compute_memory_barrier *body = (const void *)next;
      MTLBarrierScope scope = barrier_scope(body->scope);
      if (!scope) {
        wmt3_command_fail(state, @"compute barrier has no scope");
        break;
      }
      [encoder memoryBarrierWithScope:scope];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_compute_executecommands *body = (const void *)next;
      id<MTLIndirectCommandBuffer> icb = (id<MTLIndirectCommandBuffer>)body->indirect_command_buffer;
      if (!icb) {
        wmt3_command_fail(state, @"missing compute indirect command buffer");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)icb);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder executeCommandsInBuffer:icb withRange:NSMakeRange((NSUInteger)body->location, (NSUInteger)body->length)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_compute_executecommands_indirect *body = (const void *)next;
      id<MTLIndirectCommandBuffer> icb = (id<MTLIndirectCommandBuffer>)body->indirect_command_buffer;
      id<MTLBuffer> range_buffer = (id<MTLBuffer>)body->indirect_buffer;
      if (!icb || !range_buffer) {
        wmt3_command_fail(state, @"missing compute indirect command buffer or range buffer");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)icb);
      resident_allocation(state, (id<MTLAllocation>)range_buffer);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder executeCommandsInBuffer:icb
                        indirectBuffer:range_buffer
                  indirectBufferOffset:(NSUInteger)body->indirect_buffer_offset];
      break;
    }
    }
  }
}

/* Blit stream ----------------------------------------------------------- */

static void
read_blit_commands(WMT3Encoder *state, const struct wmtcmd_base *next) {
  id<MTLBlitCommandEncoder> encoder = (id<MTLBlitCommandEncoder>)state->encoder;
  for (; stream_goes_on(state, next); next = next->next.ptr) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      assert(false && "unhandled blit command type");
      wmt3_command_fail(state, @"unhandled blit command type");
      break;
    case WMTBlitCommandNop:
      break;
    case WMTBlitCommandCopyFromBufferToScratch:
    case WMTBlitCommandCopyFromBufferToBuffer: {
      const struct wmtcmd_blit_copy_from_buffer_to_buffer *body = (const void *)next;
      id<MTLBuffer> src = (id<MTLBuffer>)body->src;
      id<MTLBuffer> dst = (id<MTLBuffer>)body->dst;
      if (!src || !dst) {
        wmt3_command_fail(state, @"blit buffer copy has a missing buffer");
        break;
      }
      if (next->type == WMTBlitCommandCopyFromBufferToScratch)
        transient_allocation(state, (id<MTLAllocation>)dst);
      else
        resident_allocation(state, (id<MTLAllocation>)dst);
      resident_allocation(state, (id<MTLAllocation>)src);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder copyFromBuffer:src
                 sourceOffset:(NSUInteger)body->src_offset
                     toBuffer:dst
            destinationOffset:(NSUInteger)body->dst_offset
                         size:(NSUInteger)body->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromScratchToTexture:
    case WMTBlitCommandCopyFromBufferToTexture: {
      const struct wmtcmd_blit_copy_from_buffer_to_texture *body = (const void *)next;
      id<MTLBuffer> src = (id<MTLBuffer>)body->src;
      id<MTLTexture> dst = (id<MTLTexture>)body->dst;
      if (!src || !dst) {
        wmt3_command_fail(state, @"blit buffer-to-texture copy has a missing resource");
        break;
      }
      if (next->type == WMTBlitCommandCopyFromScratchToTexture)
        transient_allocation(state, (id<MTLAllocation>)src);
      else
        resident_allocation(state, (id<MTLAllocation>)src);
      resident_allocation(state, (id<MTLAllocation>)dst);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder copyFromBuffer:src
                 sourceOffset:(NSUInteger)body->src_offset
            sourceBytesPerRow:(NSUInteger)body->bytes_per_row
          sourceBytesPerImage:(NSUInteger)body->bytes_per_image
                   sourceSize:metal_size(body->size)
                    toTexture:dst
             destinationSlice:(NSUInteger)body->slice
             destinationLevel:(NSUInteger)body->level
            destinationOrigin:metal_origin(body->origin)
                      options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToScratch:
    case WMTBlitCommandCopyFromTextureToBuffer: {
      const struct wmtcmd_blit_copy_from_texture_to_buffer *body = (const void *)next;
      id<MTLTexture> src = (id<MTLTexture>)body->src;
      id<MTLBuffer> dst = (id<MTLBuffer>)body->dst;
      if (!src || !dst) {
        wmt3_command_fail(state, @"blit texture-to-buffer copy has a missing resource");
        break;
      }
      if (next->type == WMTBlitCommandCopyFromTextureToScratch)
        transient_allocation(state, (id<MTLAllocation>)dst);
      else
        resident_allocation(state, (id<MTLAllocation>)dst);
      resident_allocation(state, (id<MTLAllocation>)src);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder copyFromTexture:src
                   sourceSlice:(NSUInteger)body->slice
                   sourceLevel:(NSUInteger)body->level
                  sourceOrigin:metal_origin(body->origin)
                    sourceSize:metal_size(body->size)
                      toBuffer:dst
             destinationOffset:(NSUInteger)body->offset
        destinationBytesPerRow:(NSUInteger)body->bytes_per_row
      destinationBytesPerImage:(NSUInteger)body->bytes_per_image
                       options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      const struct wmtcmd_blit_copy_from_texture_to_texture *body = (const void *)next;
      id<MTLTexture> src = (id<MTLTexture>)body->src;
      id<MTLTexture> dst = (id<MTLTexture>)body->dst;
      if (!src || !dst) {
        wmt3_command_fail(state, @"blit texture copy has a missing texture");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)src);
      resident_allocation(state, (id<MTLAllocation>)dst);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder copyFromTexture:src
                   sourceSlice:(NSUInteger)body->src_slice
                   sourceLevel:(NSUInteger)body->src_level
                  sourceOrigin:metal_origin(body->src_origin)
                    sourceSize:metal_size(body->src_size)
                     toTexture:dst
              destinationSlice:(NSUInteger)body->dst_slice
              destinationLevel:(NSUInteger)body->dst_level
             destinationOrigin:metal_origin(body->dst_origin)];
      break;
    }
    case WMTBlitCommandGenerateMipmaps: {
      const struct wmtcmd_blit_generate_mipmaps *body = (const void *)next;
      id<MTLTexture> texture = (id<MTLTexture>)body->texture;
      if (!texture) {
        wmt3_command_fail(state, @"generate mipmaps has no texture");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)texture);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder generateMipmapsForTexture:texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      const struct wmtcmd_blit_fillbuffer *body = (const void *)next;
      id<MTLBuffer> buffer = (id<MTLBuffer>)body->buffer;
      if (!buffer) {
        wmt3_command_fail(state, @"fill buffer has no buffer");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)buffer);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder fillBuffer:buffer
                    range:NSMakeRange((NSUInteger)body->offset, (NSUInteger)body->length)
                    value:body->value];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      const struct wmtcmd_blit_copy_texture *body = (const void *)next;
      id<MTLTexture> src = (id<MTLTexture>)body->src;
      id<MTLTexture> dst = (id<MTLTexture>)body->dst;
      if (!src || !dst) {
        wmt3_command_fail(state, @"blit copy texture has a missing texture");
        break;
      }
      resident_allocation(state, (id<MTLAllocation>)src);
      resident_allocation(state, (id<MTLAllocation>)dst);
      if (state->failed || state->owner->feedback.error)
        break;
      [encoder copyFromTexture:src toTexture:dst];
      break;
    }
    }
  }
}

/* Entry point ----------------------------------------------------------- */

void
wmt3_encode_stream(WMT3Encoder *state, enum WMTMetal4Stream kind, const struct wmtcmd_base *head) {
  if (!state || !state->owner)
    return;
  if (state->failed || state->owner->feedback.error)
    return;
  if (kind != WMTMetal4Render && kind != WMTMetal4Compute && kind != WMTMetal4Blit) {
    wmt3_command_fail(
        state, kind == WMTMetal4AccelerationStructure
                   ? @"acceleration structure stream is not supported on the Metal 3 backend"
                   : @"invalid Metal 4 stream"
    );
    return;
  }
  if (!head)
    return;
  if (!state->encoder) {
    wmt3_command_fail(state, @"no active Metal 3 encoder");
    return;
  }
  switch (kind) {
  case WMTMetal4Render:
    if (state->kind != WMT3EncoderKindRender) {
      wmt3_command_fail(state, @"render stream does not match active encoder");
      return;
    }
    read_render_commands(state, head);
    break;
  case WMTMetal4Compute:
    if (state->kind == WMT3EncoderKindBlit) {
      id<MTLBlitCommandEncoder> blit = (id<MTLBlitCommandEncoder>)state->encoder;
      for (const struct wmtcmd_base *op = head; op; op = op->next.ptr) {
        const struct wmtcmd_compute_fence_op *body = (const void *)op;
        if (op->type == WMTComputeCommandWaitForFence) {
          [blit waitForFence:(id<MTLFence>)body->fence];
        } else if (op->type == WMTComputeCommandUpdateFence) {
          [blit updateFence:(id<MTLFence>)body->fence];
          state->overlaps = YES;
        } else {
          wmt3_command_fail(state, @"unexpected compute operation in a copy pass");
          return;
        }
      }
      break;
    }
    if (state->kind != WMT3EncoderKindCompute) {
      wmt3_command_fail(state, @"compute stream does not match active encoder");
      return;
    }
    read_compute_commands(state, head);
    break;
  case WMTMetal4Blit:
    if (state->kind != WMT3EncoderKindBlit) {
      wmt3_command_fail(state, @"blit stream does not match active encoder");
      return;
    }
    read_blit_commands(state, head);
    break;
  default:
    break;
  }
}
