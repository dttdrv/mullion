#ifndef __WINEMETAL_CALLS_H
#define __WINEMETAL_CALLS_H

// MullionBridge call schema: every bridge call is defined once here.
// From this single table:
// - enum WMTUnixCall (call codes)
// - winemetal.h (C WINEMETAL_API prototypes)
// - winemetal_thunks.h (_Alignas(8) ABI-independent parameter blocks)
// - winemetal_thunks.c (Windows PE thunks + diagnostic call names)
// - Metal.hpp (typed C++ wrapper methods with explicit ownership)
// - unix/ (native prototypes, unpackers, and Wine dispatch tables)
//
// Ownership tags on class methods (prepend obj_handle_t _self on the C side):
// - OWN(c_name, method, RetClass, params):    returns +1 retained handle -> Reference<RetClass>
// - BORROW(c_name, method, RetClass, params): returns borrowed/autoreleased handle -> RetClass
// - RET(c_name, method, c_ret, params):       returns value
// - VOID(c_name, method, params):             returns void
// - S_OWN / S_BORROW:                         static class method (no _self)
//
// Parameter tags (all pointer-bearing parameters cross as _Alignas(8) uint64_t):
// - MB_VAL(type, name):       fixed-width value
// - MB_DEF(type, name, def):  value with C++ default argument
// - MB_OBJ(Class, name):      handle (obj_handle_t in C, Class in C++)
// - MB_REF(Struct, name):     mutable struct pointer / C++ reference
// - MB_CREF(Struct, name):    const struct pointer / C++ const reference
// - MB_OUT(type, name):      out scalar pointer / C++ reference
// - MB_ERR(name):             out retained NSError handle / Reference<Error> &
// - MB_PTR(type, name):       raw pointer or intptr_t

#define MB_OBJECT_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  VOID(NSObject_retain, retain, ()) \
  VOID(NSObject_release, release, ())

#define MB_STRING_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  S_BORROW(NSString_string, string, String, (MB_PTR(const char *, data), MB_VAL(enum WMTStringEncoding, encoding))) \
  RET(NSString_getCString, getCString, bool, (MB_PTR(char *, buffer), MB_VAL(uint64_t, maxLength), MB_VAL(enum WMTStringEncoding, encoding))) \
  RET(NSString_lengthOfBytesUsingEncoding, lengthOfBytesUsingEncoding, uint64_t, (MB_VAL(enum WMTStringEncoding, encoding)))

#define MB_DISPATCHDATA_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  RET(DispatchData_getBytes, getBytes, uint64_t, (MB_PTR(void *, buffer), MB_VAL(uint64_t, size)))

#define MB_SHAREDEVENT_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  RET(MTLSharedEvent_signaledValue, signaledValue, uint64_t, ()) \
  VOID(MTLSharedEvent_signalValue, signalValue, (MB_VAL(uint64_t, value))) \
  RET(MTLSharedEvent_createMachPort, createMachPort, mach_port_t, ()) \
  RET(MTLSharedEvent_waitUntilSignaledValue, waitUntilSignaledValue, bool, (MB_VAL(uint64_t, value), MB_VAL(uint64_t, timeout)))

#define MB_COUNTERSAMPLEBUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  VOID(MTLCounterSampleBuffer_resolveCounterRange, resolveCounterRange, (MB_VAL(uint32_t, start), MB_VAL(uint32_t, len), MB_PTR(void *, data_out), MB_VAL(uint64_t, data_length)))

#define MB_RESOURCE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  RET(MTLResource_allocatedSize, allocatedSize, uint64_t, ())

#define MB_TEXTURE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  OWN(MTLTexture_newTextureView, newTextureView, Texture, (MB_VAL(enum WMTPixelFormat, format), MB_VAL(enum WMTTextureType, texture_type), MB_VAL(uint16_t, level_start), MB_VAL(uint16_t, level_count), MB_VAL(uint16_t, slice_start), MB_VAL(uint16_t, slice_count), MB_VAL(struct WMTTextureSwizzleChannels, swizzle), MB_OUT(uint64_t, out_gpu_resource_id))) \
  RET(MTLTexture_pixelFormat, pixelFormat, enum WMTPixelFormat, ()) \
  RET(MTLTexture_width, width, uint64_t, ()) \
  RET(MTLTexture_height, height, uint64_t, ()) \
  RET(MTLTexture_depth, depth, uint64_t, ()) \
  RET(MTLTexture_arrayLength, arrayLength, uint64_t, ()) \
  RET(MTLTexture_mipmapLevelCount, mipmapLevelCount, uint64_t, ())

#define MB_BUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  OWN(MTLBuffer_newTexture, newTexture, Texture, (MB_REF(WMTTextureInfo, info), MB_VAL(uint64_t, offset), MB_VAL(uint64_t, bytes_per_row)))

#define MB_HEAP_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  OWN(MTLHeap_newBuffer, newBuffer, Buffer, (MB_REF(WMTBufferInfo, info), MB_DEF(uint64_t, offset, ~0ull))) \
  OWN(MTLHeap_newTexture, newTexture, Texture, (MB_REF(WMTTextureInfo, info), MB_DEF(uint64_t, offset, ~0ull)))

#define MB_COMMANDENCODER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  VOID(MTLCommandEncoder_endEncoding, endEncoding, ()) \
  VOID(MTLCommandEncoder_setLabel, setLabel, (MB_OBJ(String, label)))

#define MB_COMPUTEPIPELINESTATE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  RET(MTLComputePipelineState_maxTotalThreadsPerThreadgroup, maxTotalThreadsPerThreadgroup, uint64_t, ()) \
  RET(MTLComputePipelineState_staticThreadgroupMemoryLength, staticThreadgroupMemoryLength, uint64_t, ()) \
  RET(MTLComputePipelineState_threadExecutionWidth, threadExecutionWidth, uint64_t, ()) \
  OWN(MTLComputePipelineState_newVisibleFunctionTable, newVisibleFunctionTable, VisibleFunctionTable, (MB_PTR(const obj_handle_t *, functions), MB_VAL(uint64_t, function_count)))

#define MB_RENDERPIPELINESTATE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  RET(MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid, maxTotalThreadgroupsPerMeshGrid, uint64_t, ())

#define MB_METALDRAWABLE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  BORROW(MetalDrawable_texture, texture, Texture, ()) \
  VOID(MetalDrawable_countPresent, countPresent, (MB_OBJ(PresentStatistics, statistics), MB_VAL(uint64_t, number)))

#define MB_METALLAYER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  BORROW(MetalLayer_nextDrawable, nextDrawable, MetalDrawable, ()) \
  VOID(MetalLayer_setProps, setProps, (MB_CREF(WMTLayerProps, props))) \
  VOID(MetalLayer_getProps, getProps, (MB_REF(WMTLayerProps, props))) \
  RET(MetalLayer_setColorSpace, setColorSpace, bool, (MB_VAL(enum WMTColorSpace, colorspace)))

#define MB_RESIDENCYSET_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  VOID(MTLResidencySet_commit, commit, ()) \
  VOID(MTLResidencySet_requestResidency, requestResidency, ())

#define MB_COMMANDBUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  VOID(MTLCommandBuffer_commit, commit, ()) \
  VOID(MTLCommandBuffer_commitSignaling, commitSignaling, (MB_OBJ(SharedEvent, event), MB_VAL(uint64_t, value))) \
  VOID(MTLCommandBuffer_pushDebugGroup, pushDebugGroup, (MB_OBJ(String, name))) \
  VOID(MTLCommandBuffer_popDebugGroup, popDebugGroup, ()) \
  VOID(MTLCommandBuffer_waitUntilCompleted, waitUntilCompleted, ()) \
  VOID(MTLCommandBuffer_encodeWaitForEvent, encodeWaitForEvent, (MB_OBJ(Event, event), MB_VAL(uint64_t, value))) \
  BORROW(MTLCommandBuffer_accelerationStructureCommandEncoder, accelerationStructureCommandEncoder, AccelerationStructureCommandEncoder, ())

#define MB_MTL4COMMANDBUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  VOID(MTL4CommandBuffer_waitForEvent, encodeWaitForEvent, (MB_OBJ(Event, event), MB_VAL(uint64_t, value))) \
  VOID(MTL4CommandBuffer_orderAliases, orderAliases, (MB_DEF(bool, inside, false))) \
  VOID(MTL4CommandBuffer_commit, commit, (MB_OBJ(ResidencySet, tiles))) \
  VOID(MTL4CommandBuffer_waitUntilCompleted, waitUntilCompleted, ()) \
  VOID(MTL4CommandBuffer_waitForGPU, waitForGPU, ()) \
  RET(MTL4CommandBuffer_feedback, feedback, struct WMTMetal4Feedback, ())

#define MB_MTL4COMMANDQUEUE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  OWN(MTL4CommandBuffer_new, newCommandBuffer, Metal4CommandBuffer, (MB_OBJ(Fence, fence), MB_OBJ(SharedEvent, event), MB_VAL(uint64_t, value), MB_VAL(struct WMTMetal4BindingLayout, bindings))) \
  RET(MTL4CommandQueue_feedback, feedbackCounts, struct WMTMetal4QueueFeedback, ())

#define MB_COMMANDQUEUE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  BORROW(MTLCommandQueue_commandBuffer, commandBuffer, CommandBuffer, ())

#define MB_LIBRARY_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  OWN(MTLLibrary_newFunction, newFunction, Function, (MB_PTR(const char *, name))) \
  OWN(MTLLibrary_newFunctionWithConstants, newFunctionWithConstants, Function, (MB_PTR(const char *, name), MB_PTR(const struct WMTFunctionConstant *, constants), MB_VAL(uint32_t, num_constants), MB_ERR(err_out)))

#define MB_BINARYARCHIVE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  RET(MTLBinaryArchive_add, add, bool, (MB_OBJ(Object, pipeline)))

#define MB_DEVICE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW)                                                       \
  RET(MTLDevice_recommendedMaxWorkingSetSize, recommendedMaxWorkingSetSize, uint64_t, ())                              \
  RET(MTLDevice_maxBufferLength, maxBufferLength, uint64_t, ())                                                        \
  RET(MTLDevice_currentAllocatedSize, currentAllocatedSize, uint64_t, ())                                              \
  BORROW(MTLDevice_name, name, String, ())                                                                             \
  RET(MTLDevice_registryID, registryID, uint64_t, ())                                                                  \
  VOID(                                                                                                                \
      MTLDevice_sampleTimestamps, sampleTimestamps, (MB_OUT(uint64_t, cpu_timestamp), MB_OUT(uint64_t, gpu_timestamp)) \
  )                                                                                                                    \
  RET(MTLDevice_gpuCoreCount, gpuCoreCount, uint64_t, ())                                                              \
  RET(MTLDevice_maxThreadgroupMemoryLength, maxThreadgroupMemoryLength, uint64_t, ())                                  \
  RET(MTLDevice_maxThreadsPerThreadgroup, maxThreadsPerThreadgroup, uint64_t, ())                                      \
  RET(MTLDevice_supportsPlacementSparse, supportsPlacementSparse, bool, ())                                            \
  RET(MTLDevice_sparseTileSizeInBytes, sparseTileSizeInBytes, uint64_t, (MB_VAL(enum WMTSparsePageSize, page_size)))   \
  RET(MTLDevice_sparseTileSize, sparseTileSize, struct WMTSize,                                                        \
      (MB_VAL(enum WMTTextureType, type), MB_VAL(enum WMTPixelFormat, format), MB_VAL(uint32_t, sample_count),         \
       MB_VAL(enum WMTSparsePageSize, page_size)))                                                                     \
  OWN(MTLDevice_newPlacementSparseBuffer, newPlacementSparseBuffer, Buffer,                                            \
      (MB_VAL(uint64_t, length), MB_VAL(enum WMTResourceOptions, options), MB_VAL(enum WMTSparsePageSize, page_size),  \
       MB_OUT(uint64_t, gpu_address)))                                                                                 \
  OWN(MTLDevice_newMTL4CommandQueue, newMTL4CommandQueue, MTL4CommandQueue, ())                                        \
  OWN(MTLDevice_newCommandQueue, newCommandQueue, CommandQueue, (MB_VAL(uint64_t, maxCommandBufferCount)))             \
  OWN(MTLDevice_newSharedEvent, newSharedEvent, SharedEvent, ())                                                       \
  OWN(MTLDevice_newSharedEventWithMachPort, newSharedEventWithMachPort, SharedEvent, (MB_VAL(mach_port_t, mach_port))) \
  OWN(MTLDevice_newBuffer, newBuffer, Buffer, (MB_REF(WMTBufferInfo, info)))                                           \
  OWN(MTLDevice_newSamplerState, newSamplerState, SamplerState, (MB_REF(WMTSamplerInfo, info)))                        \
  OWN(MTLDevice_newDepthStencilState, newDepthStencilState, DepthStencilState, (MB_CREF(WMTDepthStencilInfo, info)))   \
  OWN(MTLDevice_newTexture, newTexture, Texture, (MB_REF(WMTTextureInfo, info)))                                       \
  OWN(MTLDevice_newLibrary, newLibrary, Library, (MB_OBJ(DispatchData, data), MB_ERR(err_out)))                        \
  OWN(MTLDevice_newLinkedComputePipelineState, newLinkedComputePipelineState, ComputePipelineState,                    \
      (MB_CREF(WMTLinkedComputePipelineInfo, info), MB_ERR(err_out)))                                                  \
  OWN(MTLDevice_newRenderPipelineState, newRenderPipelineState, RenderPipelineState,                                   \
      (MB_CREF(WMTRenderPipelineInfo, info), MB_ERR(err_out)))                                                         \
  OWN(MTLDevice_newComputePipelineState, newComputePipelineState, ComputePipelineState,                                \
      (MB_CREF(WMTComputePipelineInfo, info), MB_ERR(err_out)))                                                        \
  OWN(MTLDevice_newMeshRenderPipelineState, newRenderPipelineState, RenderPipelineState,                               \
      (MB_CREF(WMTMeshRenderPipelineInfo, info), MB_ERR(err_out)))                                                     \
  OWN(MTLDevice_newTileRenderPipelineState, newRenderPipelineState, RenderPipelineState,                               \
      (MB_CREF(WMTTileRenderPipelineInfo, info), MB_ERR(err_out)))                                                     \
  OWN(MTLDevice_newFence, newFence, Fence, ())                                                                         \
  OWN(MTLDevice_newResidencySet, newResidencySet, ResidencySet, (MB_VAL(uint64_t, init_capacity), MB_ERR(err_out)))    \
  VOID(MTLDevice_accelerationStructureSizes, accelerationStructureSizes, (MB_REF(WMTAccelerationStructureInfo, info))) \
  OWN(MTLDevice_newAccelerationStructure, newAccelerationStructure, AccelerationStructure,                             \
      (MB_VAL(uint64_t, size), MB_OUT(uint64_t, gpu_resource_id)))                                                     \
  OWN(MTLDevice_newHeap, newHeap, Heap, (MB_CREF(WMTHeapInfo, info)))                                                  \
  RET(MTLDevice_heapBufferSizeAndAlign, heapBufferSizeAndAlign, struct WMTSizeAndAlign,                                \
      (MB_VAL(uint64_t, length), MB_VAL(enum WMTResourceOptions, options)))                                            \
  RET(MTLDevice_heapTextureSizeAndAlign, heapTextureSizeAndAlign, struct WMTSizeAndAlign,                              \
      (MB_REF(WMTTextureInfo, info)))                                                                                  \
  RET(MTLDevice_minimumLinearTextureAlignmentForPixelFormat, minimumLinearTextureAlignmentForPixelFormat, uint64_t,    \
      (MB_VAL(enum WMTPixelFormat, format)))                                                                           \
  RET(MTLDevice_supportsFamily, supportsFamily, bool, (MB_VAL(enum WMTGPUFamily, gpu_family)))                         \
  RET(MTLDevice_supportsBCTextureCompression, supportsBCTextureCompression, bool, ())                                  \
  RET(MTLDevice_supports32BitFloatFiltering, supports32BitFloatFiltering, bool, ())                                    \
  RET(MTLDevice_supports32BitMSAA, supports32BitMSAA, bool, ())                                                        \
  RET(MTLDevice_supportsShaderBarycentricCoordinates, supportsShaderBarycentricCoordinates, bool, ())                  \
  RET(MTLDevice_supportsSamplerReduction, supportsSamplerReduction, bool, ())                                          \
  RET(MTLDevice_maxArgumentBufferSamplerCount, maxArgumentBufferSamplerCount, uint64_t, ())                            \
  RET(MTLDevice_sparseResidencyInTiles, sparseResidencyInTiles, bool, ())                                              \
  RET(MTLDevice_supportsTextureSampleCount, supportsTextureSampleCount, bool, (MB_VAL(uint8_t, sample_count)))         \
  OWN(MTLDevice_newTemporalScaler, newTemporalScaler, FXTemporalScaler, (MB_CREF(WMTFXTemporalScalerInfo, info)))      \
  OWN(MTLDevice_newSpatialScaler, newSpatialScaler, FXSpatialScaler, (MB_CREF(WMTFXSpatialScalerInfo, info)))          \
  OWN(MTLDevice_newDenoisedScaler, newDenoisedScaler, FXDenoisedScaler, (MB_CREF(WMTFXDenoisedScalerInfo, info)))      \
  OWN(MTLDevice_newFrameInterpolator, newFrameInterpolator, FXFrameInterpolator,                                       \
      (MB_CREF(WMTFXFrameInterpolatorInfo, info)))                                                                     \
  OWN(MTLDevice_newBinaryArchive, newBinaryArchive, BinaryArchive, (MB_PTR(const char *, url), MB_ERR(err_out)))       \
  RET(MTLDevice_supportsFXSpatialScaler, supportsFXSpatialScaler, bool, ())                                            \
  RET(MTLDevice_supportsFXTemporalScaler, supportsFXTemporalScaler, bool, ())                                          \
  RET(MTLDevice_supportsFXDenoisedScaler, supportsFXDenoisedScaler, bool, ())                                          \
  VOID(                                                                                                                \
      MTLDevice_setShouldMaximizeConcurrentCompilation, setShouldMaximizeConcurrentCompilation, (MB_VAL(bool, value))  \
  )                                                                                                                    \
  OWN(MTLDevice_newSharedTexture, newSharedTexture, Texture, (MB_REF(WMTTextureInfo, info)))                           \
  OWN(MTLDevice_newIndirectCommandBuffer, newIndirectCommandBuffer, IndirectCommandBuffer,                             \
      (MB_REF(WMTIndirectCommandBufferInfo, info), MB_VAL(uint64_t, max_count),                                        \
       MB_VAL(enum WMTResourceOptions, options)))

#define MB_CAPTUREMANAGER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  S_BORROW(MTLCaptureManager_sharedCaptureManager, sharedCaptureManager, CaptureManager, ()) \
  RET(MTLCaptureManager_startCapture, startCapture, bool, (MB_REF(WMTCaptureInfo, info))) \
  VOID(MTLCaptureManager_stopCapture, stopCapture, ())

#define MB_DEVELOPERHUD_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  S_BORROW(DeveloperHUDProperties_instance, instance, DeveloperHUDProperties, ()) \
  RET(DeveloperHUDProperties_addLabel, addLabel, bool, (MB_OBJ(String, label), MB_OBJ(String, after))) \
  VOID(DeveloperHUDProperties_updateLabel, updateLabel, (MB_OBJ(String, label), MB_OBJ(String, value))) \
  VOID(DeveloperHUDProperties_remove, remove, (MB_OBJ(String, label)))

#define MB_CACHEREADER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  S_OWN(CacheReader_alloc_init, alloc_init, CacheReader, (MB_PTR(const char *, path), MB_VAL(uint64_t, version))) \
  OWN(CacheReader_get, get, DispatchData, (MB_PTR(const void *, key), MB_VAL(uint64_t, length)))

#define MB_CACHEWRITER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  S_OWN(CacheWriter_alloc_init, alloc_init, CacheWriter, (MB_PTR(const char *, path), MB_VAL(uint64_t, version))) \
  VOID(CacheWriter_set, set, (MB_PTR(const void *, key), MB_VAL(uint64_t, key_length), MB_OBJ(DispatchData, value)))

// CaptureManager stays inside the first WMTLegacyDiagCallCount (177) slots for WMTDiagCallTotals callers.
#define MB_ALL_CLASS_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_OBJECT_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_STRING_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_CAPTUREMANAGER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_DISPATCHDATA_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_SHAREDEVENT_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_COUNTERSAMPLEBUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_RESOURCE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_TEXTURE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_BUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_HEAP_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_COMMANDENCODER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_COMPUTEPIPELINESTATE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_RENDERPIPELINESTATE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_METALDRAWABLE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_METALLAYER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_RESIDENCYSET_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_COMMANDBUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_MTL4COMMANDBUFFER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_MTL4COMMANDQUEUE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_COMMANDQUEUE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_LIBRARY_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_BINARYARCHIVE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_DEVICE_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_DEVELOPERHUD_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_CACHEREADER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW) \
  MB_CACHEWRITER_CALLS(OWN, BORROW, RET, VOID, S_OWN, S_BORROW)

// Free, helper-backed, handwritten (X), and airconv (T) calls.
#define MB_FREE_CALLS(R, D, X, T)                                                                                      \
  R(NSArray_object, obj_handle_t, (MB_VAL(obj_handle_t, array), MB_VAL(uint64_t, index)))                              \
  R(NSArray_count, uint64_t, (MB_VAL(obj_handle_t, array)))                                                            \
  X(MTLCopyAllDevices)                                                                                                 \
  R(NSAutoreleasePool_alloc_init, obj_handle_t, ())                                                                    \
  R(NSObject_description, obj_handle_t, (MB_VAL(obj_handle_t, nserror)))                                               \
  R(NSString_alloc_init, obj_handle_t, (MB_PTR(const char *, data), MB_VAL(enum WMTStringEncoding, encoding)))         \
  D(MTLAccelerationStructureCommandEncoder_encodeCommands,                                                             \
    (MB_VAL(obj_handle_t, encoder), MB_PTR(const struct wmtcmd_base *, cmd_head)))                                     \
  D(MTLTexture_replaceRegion,                                                                                          \
    (MB_VAL(obj_handle_t, texture), MB_VAL(struct WMTOrigin, origin), MB_VAL(struct WMTSize, size),                    \
     MB_VAL(uint64_t, level), MB_VAL(uint64_t, slice), MB_VAL(struct WMTMemoryPointer, data),                          \
     MB_VAL(uint64_t, bytes_per_row), MB_VAL(uint64_t, bytes_per_image)))                                              \
  D(MTLTexture_getBytes,                                                                                               \
    (MB_VAL(obj_handle_t, texture), MB_VAL(struct WMTOrigin, origin), MB_VAL(struct WMTSize, size),                    \
     MB_VAL(uint64_t, level), MB_VAL(uint64_t, slice), MB_VAL(struct WMTMemoryPointer, data),                          \
     MB_VAL(uint64_t, bytes_per_row), MB_VAL(uint64_t, bytes_per_image)))                                              \
  D(MTLTexture_sparseTail, (MB_VAL(obj_handle_t, texture), MB_PTR(uint64_t *, first_mip), MB_PTR(uint64_t *, bytes)))  \
  D(MTLBuffer_updateContents, (MB_VAL(obj_handle_t, buffer), MB_VAL(uint64_t, offset),                                 \
                               MB_VAL(struct WMTConstMemoryPointer, data), MB_VAL(uint64_t, length)))                  \
  D(MTL4CommandBuffer_encodeTemporalScale,                                                                             \
    (MB_VAL(obj_handle_t, cmdbuf), MB_VAL(obj_handle_t, scaler), MB_VAL(obj_handle_t, color),                          \
     MB_VAL(obj_handle_t, output), MB_VAL(obj_handle_t, depth), MB_VAL(obj_handle_t, motion),                          \
     MB_VAL(obj_handle_t, exposure), MB_VAL(obj_handle_t, reactive), MB_VAL(obj_handle_t, fence),                      \
     MB_PTR(const struct WMTFXTemporalScalerProps *, props)))                                                          \
  D(MTL4CommandBuffer_encodeSpatialScale,                                                                              \
    (MB_VAL(obj_handle_t, cmdbuf), MB_VAL(obj_handle_t, scaler), MB_VAL(obj_handle_t, color),                          \
     MB_VAL(obj_handle_t, output), MB_VAL(obj_handle_t, fence), MB_VAL(uint32_t, content_width),                       \
     MB_VAL(uint32_t, content_height)))                                                                                \
  D(MTL4CommandBuffer_encodeDenoisedScale,                                                                             \
    (MB_VAL(obj_handle_t, cmdbuf), MB_VAL(obj_handle_t, scaler), MB_PTR(const struct WMTFXDenoisedScaleArgs *, args))) \
  D(MTL4CommandBuffer_encodeFrameInterpolation, (MB_VAL(obj_handle_t, cmdbuf), MB_VAL(obj_handle_t, interpolator),     \
                                                 MB_PTR(const struct WMTFXFrameInterpolateArgs *, args)))              \
  R(CreateMetalViewFromHWND, obj_handle_t,                                                                             \
    (MB_PTR(intptr_t, hwnd), MB_PTR(const struct WMTWindowPlacement *, placement), MB_VAL(obj_handle_t, device),       \
     MB_PTR(obj_handle_t *, layer)))                                                                                   \
  D(ReleaseMetalView, (MB_VAL(obj_handle_t, view)))                                                                    \
  R(MetalView_setPlacement, bool, (MB_VAL(obj_handle_t, view), MB_PTR(const struct WMTWindowPlacement *, placement)))  \
  R(MetalView_isOccluded, bool, (MB_VAL(obj_handle_t, view)))                                                          \
  R(MetalView_waitUntilVisible, bool, (MB_VAL(obj_handle_t, view), MB_VAL(uint32_t, timeout_ms)))                      \
  T(SM50Initialize)                                                                                                    \
  T(SM50Destroy)                                                                                                       \
  T(SM50Compile)                                                                                                       \
  T(SM50GetCompiledBitcode)                                                                                            \
  T(SM50DestroyBitcode)                                                                                                \
  T(SM50GetErrorMessage)                                                                                               \
  T(SM50FreeError)                                                                                                     \
  T(SM50CompileGeometryPipelineVertex)                                                                                 \
  T(SM50CompileGeometryPipelineGeometry)                                                                               \
  T(SM50CompileRayDispatcher)                                                                                          \
  T(SM50CompileTessellationPipelineHull)                                                                               \
  T(SM50CompileTessellationPipelineDomain)                                                                             \
  T(SM50GetArgumentsInfo)                                                                                              \
  T(SM50GetRayShader)                                                                                                  \
  R(CGColorSpace_checkColorSpaceSupported, bool, (MB_VAL(enum WMTColorSpace, colorspace)))                             \
  R(WMTGetPrimaryDisplayId, uint32_t, ())                                                                              \
  R(WMTGetSecondaryDisplayId, uint32_t, ())                                                                            \
  R(WMTGetDisplayId, uint32_t, (MB_VAL(uint32_t, number)))                                                             \
  D(WMTGetDisplayDescription, (MB_VAL(uint32_t, display_id), MB_PTR(struct WMTDisplayDescription *, desc)))            \
  R(WMTGetDisplayGeneration, uint64_t, ())                                                                             \
  R(WMTQueryDisplaySetting, bool,                                                                                      \
    (MB_VAL(uint32_t, display_id), MB_PTR(enum WMTColorSpace *, colorspace),                                           \
     MB_PTR(struct WMTHDRMetadata *, metadata)))                                                                       \
  D(WMTUpdateDisplaySetting, (MB_VAL(uint32_t, display_id), MB_VAL(enum WMTColorSpace, colorspace),                    \
                              MB_PTR(const struct WMTHDRMetadata *, metadata)))                                        \
  D(WMTQueryDisplaySettingForLayer,                                                                                    \
    (MB_VAL(obj_handle_t, layer), MB_PTR(uint64_t *, version), MB_PTR(enum WMTColorSpace *, colorspace),               \
     MB_PTR(struct WMTHDRMetadata *, metadata), MB_PTR(struct WMTEDRValue *, edr_value)))                              \
  D(MTLSharedEvent_setWin32EventAtValue,                                                                               \
    (MB_VAL(obj_handle_t, event), MB_VAL(obj_handle_t, shared_event_listener), MB_PTR(void *, nt_event_handle),        \
     MB_VAL(uint64_t, at_value), MB_VAL(bool, reference)))                                                             \
  R(SharedEventListener_create, obj_handle_t, ())                                                                      \
  D(SharedEventListener_start, (MB_VAL(obj_handle_t, shared_event_listener)))                                          \
  D(SharedEventListener_destroy, (MB_VAL(obj_handle_t, shared_event_listener)))                                        \
  D(WMTGetOSVersion, (MB_PTR(uint64_t *, major), MB_PTR(uint64_t *, minor), MB_PTR(uint64_t *, patch)))                \
  X(MTLBinaryArchive_serialize)                                                                                        \
  R(DispatchData_alloc_init, obj_handle_t, (MB_VAL(uint64_t, native_ptr), MB_VAL(uint64_t, length)))                   \
  R(DispatchData_takeBitcode, obj_handle_t, (MB_VAL(uint64_t, bitcode)))                                               \
  R(WMTSetMetalShaderCachePath, bool, (MB_PTR(const char *, path)))                                                    \
  R(WMTBootstrapRegister, bool,                                                                                        \
    (MB_PTR(const char *, name), MB_VAL(obj_handle_t, object), MB_VAL(mach_port_t, mach_port)))                        \
  R(WMTBootstrapLookUp, bool, (MB_PTR(const char *, name), MB_PTR(mach_port_t *, mach_port)))                          \
  D(WMTBootstrapKeep, (MB_PTR(const char *, name), MB_VAL(obj_handle_t, object)))                                      \
  D(MTLResidencySet_addAllocations,                                                                                    \
    (MB_VAL(obj_handle_t, residency_set), MB_PTR(const obj_handle_t *, allocations), MB_VAL(uint64_t, count)))         \
  D(MTLResidencySet_removeAllocations,                                                                                 \
    (MB_VAL(obj_handle_t, residency_set), MB_PTR(const obj_handle_t *, allocations), MB_VAL(uint64_t, count)))         \
  D(MTLCommandQueue_addResidencySet, (MB_VAL(obj_handle_t, queue), MB_VAL(obj_handle_t, residency_set)))               \
  D(MTLCommandQueue_removeResidencySet, (MB_VAL(obj_handle_t, queue), MB_VAL(obj_handle_t, set)))                      \
  R(MTLDevice_newLibraryWithSource, obj_handle_t,                                                                      \
    (MB_VAL(obj_handle_t, device), MB_PTR(const char *, source), MB_VAL(uint64_t, length),                             \
     MB_PTR(obj_handle_t *, err_out)))                                                                                 \
  R(MTLDevice_newSharedBufferWithBytes, obj_handle_t,                                                                  \
    (MB_VAL(obj_handle_t, device), MB_PTR(const void *, bytes), MB_VAL(uint64_t, length)))                             \
  R(MTLDevice_sparseTailHolds, bool,                                                                                   \
    (MB_VAL(obj_handle_t, device), MB_PTR(const struct WMTTextureInfo *, info), MB_VAL(uint32_t, block_width),         \
     MB_VAL(uint32_t, block_height), MB_VAL(uint32_t, block_bytes), MB_PTR(uint64_t *, first_mip),                     \
     MB_PTR(uint64_t *, bytes)))                                                                                       \
  D(MTLDevice_temporalScalerSupport,                                                                                   \
    (MB_VAL(obj_handle_t, device), MB_PTR(struct WMTFXTemporalScalerSupport *, support)))                              \
  R(MTLDevice_queryTimestampFrequency, uint64_t, (MB_VAL(obj_handle_t, device)))                                       \
  D(MTL4CommandQueue_updateMappings,                                                                                   \
    (MB_VAL(obj_handle_t, queue), MB_VAL(obj_handle_t, resource), MB_VAL(bool, texture), MB_VAL(obj_handle_t, heap),   \
     MB_PTR(const void *, operations), MB_VAL(uint64_t, count)))                                                       \
  D(MTL4CommandQueue_copyMappings,                                                                                     \
    (MB_VAL(obj_handle_t, queue), MB_VAL(obj_handle_t, source), MB_VAL(obj_handle_t, destination),                     \
     MB_VAL(bool, texture), MB_PTR(const void *, operations), MB_VAL(uint64_t, count)))                                \
  D(MTL4CommandQueue_event,                                                                                            \
    (MB_VAL(obj_handle_t, queue), MB_VAL(obj_handle_t, event), MB_VAL(uint64_t, value), MB_VAL(bool, wait)))           \
  D(MTL4CommandQueue_agePools, (MB_VAL(obj_handle_t, queue), MB_VAL(bool, drain)))                                     \
  R(MTL4CommandBuffer_encoder, obj_handle_t,                                                                           \
    (MB_VAL(obj_handle_t, buffer), MB_VAL(enum WMTMetal4Stream, kind),                                                 \
     MB_PTR(const struct WMTRenderPassInfo *, render), MB_PTR(struct WMTSampleBufferAttachmentInfo *, samples)))       \
  D(MTL4CommandEncoder_encodeCommands,                                                                                 \
    (MB_VAL(obj_handle_t, encoder), MB_VAL(enum WMTMetal4Stream, kind), MB_PTR(const struct wmtcmd_base *, head)))     \
  D(MTL4CommandEncoder_endEncoding, (MB_VAL(obj_handle_t, encoder), MB_VAL(bool, segment)))                            \
  R(MTL4CounterHeap_new, obj_handle_t, (MB_VAL(obj_handle_t, device), MB_VAL(uint64_t, count)))                        \
  D(MTL4CommandBuffer_present, (MB_VAL(obj_handle_t, buffer), MB_VAL(obj_handle_t, drawable), MB_VAL(double, after)))  \
  R(WMTDiagWrite, uint32_t, (MB_PTR(const char *, directory), MB_PTR(const char *, lines), MB_VAL(uint64_t, length)))  \
  R(WMTDiagNow, uint64_t, ())                                                                                          \
  R(WMTPresentStatistics_new, obj_handle_t, ())                                                                        \
  D(WMTPresentStatistics_get, (MB_VAL(obj_handle_t, statistics), MB_PTR(struct WMTPresentStatistics *, out)))          \
  R(WMTGPUStatistics, uint64_t, (MB_VAL(obj_handle_t, device), MB_PTR(char *, buffer), MB_VAL(uint64_t, size)))        \
  X(WMTFlightWrite)                                                                                                    \
  R(WMTTraceWrite, bool,                                                                                               \
    (MB_PTR(const char *, directory), MB_PTR(const char *, lines), MB_VAL(uint64_t, length),                           \
     MB_VAL(bool, encoder_errors), MB_VAL(bool, memory_samples)))                                                      \
  R(WMTRemoveOtherVersions, obj_handle_t, (MB_PTR(const char *, stem), MB_PTR(const char *, kept)))                    \
  D(WMTGetMemoryState, (MB_PTR(uint64_t *, pressure), MB_PTR(uint64_t *, available)))                                  \
  R(WMTSetThreadQoS, bool, (MB_VAL(uint32_t, level)))                                                                  \
  D(WMTWaitForCPUValue, (MB_PTR(const void *, address), MB_VAL(uint64_t, value)))                                      \
  D(WMTWakeCPUWaiters, (MB_PTR(const void *, address)))                                                                \
  D(WMTGetScreenTiming, (MB_VAL(obj_handle_t, view), MB_PTR(struct WMTScreenTiming *, timing)))                        \
  D(CacheWriter_indexArchive, (MB_VAL(obj_handle_t, writer), MB_PTR(const void *, keys), MB_VAL(uint64_t, stride),     \
                               MB_VAL(uint64_t, count), MB_VAL(uint64_t, file)))                                       \
  X(CacheWriter_finish)                                                                                                \
  D(MTL4CommandBuffer_commitAndSignal, (MB_VAL(obj_handle_t, buffer)))                                                 \
  R(MTL4CommandBuffer_commitSegment, struct WMTMetal4Segment, (MB_VAL(obj_handle_t, buffer)))                          \
  D(MTL4CommandBuffer_encodeComputePass,                                                                               \
    (MB_VAL(obj_handle_t, buffer), MB_PTR(struct WMTSampleBufferAttachmentInfo *, samples),                            \
     MB_PTR(const struct WMTConstMemoryPointer *, heads), MB_PTR(const uint32_t *, kinds), MB_VAL(uint32_t, count),    \
     MB_VAL(bool, segment)))                                                                                           \
  R(MTL4CommandBuffer_encodeRenderPass, bool,                                                                          \
    (MB_VAL(obj_handle_t, buffer), MB_PTR(const struct WMTRenderPassInfo *, render),                                   \
     MB_PTR(struct WMTSampleBufferAttachmentInfo *, samples), MB_PTR(const struct wmtcmd_render_nop *, commands),      \
     MB_VAL(obj_handle_t, update)))                                                                                    \
  R(MTLBuffer_mapContents, uint64_t, (MB_VAL(obj_handle_t, buffer), MB_PTR(void *, target), MB_VAL(uint64_t, size)))   \
  R(MTLDevice_newBufferWithMemory, obj_handle_t,                                                                       \
    (MB_VAL(obj_handle_t, device), MB_REF(WMTBufferInfo, info), MB_REF(WMTBufferBacking, backing)))

#define WMT_UNPAREN(...) __VA_ARGS__
#define WMT_COMMA() ,
#define WMT_EMPTY()

#define WMT_NARG(...) WMT_NARG_(__VA_ARGS__ __VA_OPT__(,) 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)
#define WMT_NARG_(_1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, n, ...) n

#define WMT_MAP_0(m, s) m##EMPTY
#define WMT_MAP_1(m, s, a) m##a
#define WMT_MAP_2(m, s, a, ...) m##a s() WMT_MAP_1(m, s, __VA_ARGS__)
#define WMT_MAP_3(m, s, a, ...) m##a s() WMT_MAP_2(m, s, __VA_ARGS__)
#define WMT_MAP_4(m, s, a, ...) m##a s() WMT_MAP_3(m, s, __VA_ARGS__)
#define WMT_MAP_5(m, s, a, ...) m##a s() WMT_MAP_4(m, s, __VA_ARGS__)
#define WMT_MAP_6(m, s, a, ...) m##a s() WMT_MAP_5(m, s, __VA_ARGS__)
#define WMT_MAP_7(m, s, a, ...) m##a s() WMT_MAP_6(m, s, __VA_ARGS__)
#define WMT_MAP_8(m, s, a, ...) m##a s() WMT_MAP_7(m, s, __VA_ARGS__)
#define WMT_MAP_9(m, s, a, ...) m##a s() WMT_MAP_8(m, s, __VA_ARGS__)
#define WMT_MAP_10(m, s, a, ...) m##a s() WMT_MAP_9(m, s, __VA_ARGS__)
#define WMT_MAP_11(m, s, a, ...) m##a s() WMT_MAP_10(m, s, __VA_ARGS__)
#define WMT_MAP_12(m, s, a, ...) m##a s() WMT_MAP_11(m, s, __VA_ARGS__)

#define WMT_MAP_CALL(n, m, s, ...) WMT_MAP_##n(m, s __VA_OPT__(,) __VA_ARGS__)
#define WMT_MAP_N(n, m, s, ...) WMT_MAP_CALL(n, m, s __VA_OPT__(,) __VA_ARGS__)
#define WMT_MAP_(m, s, ...) WMT_MAP_N(WMT_NARG(__VA_ARGS__), m, s __VA_OPT__(,) __VA_ARGS__)
#define WMT_MAP(m, s, params) WMT_MAP_(m, s, WMT_UNPAREN params)

#define WMT_SEP_IF_(...) __VA_OPT__(,)
#define WMT_SEP_IF(params) WMT_SEP_IF_(WMT_UNPAREN params)
#define WMT_PREPEND_SELF_(...) (MB_VAL(obj_handle_t, _self) __VA_OPT__(,) __VA_ARGS__)
#define WMT_PREPEND_SELF(params) WMT_PREPEND_SELF_(WMT_UNPAREN params)

// Expands every bridge call through caller-defined MB_R, MB_D, MB_X, MB_T.
#define MB_C_OWN(c, m, cls, p)      MB_R(c, obj_handle_t, WMT_PREPEND_SELF(p))
#define MB_C_BORROW(c, m, cls, p)   MB_R(c, obj_handle_t, WMT_PREPEND_SELF(p))
#define MB_C_RET(c, m, ret, p)      MB_R(c, ret, WMT_PREPEND_SELF(p))
#define MB_C_VOID(c, m, p)          MB_D(c, WMT_PREPEND_SELF(p))
#define MB_C_S_OWN(c, m, cls, p)    MB_R(c, obj_handle_t, p)
#define MB_C_S_BORROW(c, m, cls, p) MB_R(c, obj_handle_t, p)

#define WMT_EXPAND_CALLS                                                                                               \
  MB_ALL_CLASS_CALLS(MB_C_OWN, MB_C_BORROW, MB_C_RET, MB_C_VOID, MB_C_S_OWN, MB_C_S_BORROW)                            \
  MB_FREE_CALLS(MB_R, MB_D, MB_X, MB_T)

// C parameter declarations for all parameter tags.
#define WMT_DECL_MB_VAL(type, name)      type name
#define WMT_DECL_MB_DEF(type, name, def) type name
#define WMT_DECL_MB_OBJ(cls, name)       obj_handle_t name
#define WMT_DECL_MB_REF(type, name)      struct type *name
#define WMT_DECL_MB_CREF(type, name)     const struct type *name
#define WMT_DECL_MB_OUT(type, name)     type *name
#define WMT_DECL_MB_ERR(name)            obj_handle_t *name
#define WMT_DECL_MB_PTR(type, name)      type name
#define WMT_DECL_EMPTY                void

#define MB_R(name, ...) WMTUnix_##name,
#define MB_D(name, ...) WMTUnix_##name,
#define MB_X(name)      WMTUnix_##name,
#define MB_T(name)      WMTUnix_##name,
enum WMTUnixCall {
  WMT_EXPAND_CALLS WMTUnixCallCount
};
#undef MB_R
#undef MB_D
#undef MB_X
#undef MB_T

#endif
