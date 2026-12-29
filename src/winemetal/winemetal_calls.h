#ifndef __WINEMETAL_CALLS_H
#define __WINEMETAL_CALLS_H

// the bridge's calls, in their unix call code order. each entry gives the call's name, return type and parameters
// once; winemetal.h, winemetal_thunks.h, winemetal_thunks.c and winemetal_unix.c generate prototypes, parameter
// blocks, stubs and unpackers from it. R returns a value, D returns void, X is handwritten, T is an airconv call
// with its own 32-bit thunk (thunk_name and thunk32_name). VAL is a fixed-width value parameter, PTR is a pointer
// or intptr_t crossed as uint64_t so every parameter block keeps one layout across 64-bit and i386 callers.
// a new call goes at the end
#define WMT_UNIX_CALLS(R, D, X, T) \
  D(NSObject_retain, (VAL(obj_handle_t, obj))) \
  D(NSObject_release, (VAL(obj_handle_t, obj))) \
  R(NSArray_object, obj_handle_t, (VAL(obj_handle_t, array), VAL(uint64_t, index))) \
  R(NSArray_count, uint64_t, (VAL(obj_handle_t, array))) \
  X(MTLCopyAllDevices) \
  R(MTLDevice_recommendedMaxWorkingSetSize, uint64_t, (VAL(obj_handle_t, device))) \
  R(MTLDevice_currentAllocatedSize, uint64_t, (VAL(obj_handle_t, device))) \
  R(MTLDevice_name, obj_handle_t, (VAL(obj_handle_t, device))) \
  R(NSString_getCString, uint32_t, (VAL(obj_handle_t, str), PTR(char *, buffer), VAL(uint64_t, maxLength), VAL(enum WMTStringEncoding, encoding))) \
  R(MTLDevice_newCommandQueue, obj_handle_t, (VAL(obj_handle_t, device), VAL(uint64_t, maxCommandBufferCount))) \
  R(NSAutoreleasePool_alloc_init, obj_handle_t, ()) \
  R(MTLCommandQueue_commandBuffer, obj_handle_t, (VAL(obj_handle_t, queue))) \
  D(MTLCommandBuffer_commit, (VAL(obj_handle_t, cmdbuf))) \
  D(MTLCommandBuffer_waitUntilCompleted, (VAL(obj_handle_t, cmdbuf))) \
  R(MTLCommandBuffer_status, enum WMTCommandBufferStatus, (VAL(obj_handle_t, cmdbuf))) \
  R(MTLDevice_newSharedEvent, obj_handle_t, (VAL(obj_handle_t, device))) \
  R(MTLSharedEvent_signaledValue, uint64_t, (VAL(obj_handle_t, event))) \
  D(MTLCommandBuffer_encodeSignalEvent, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  R(MTLDevice_newBuffer, obj_handle_t, (VAL(obj_handle_t, device), PTR(struct WMTBufferInfo *, info))) \
  R(MTLDevice_newSamplerState, obj_handle_t, (VAL(obj_handle_t, device), PTR(struct WMTSamplerInfo *, info))) \
  R(MTLDevice_newDepthStencilState, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTDepthStencilInfo *, info))) \
  R(MTLDevice_newTexture, obj_handle_t, (VAL(obj_handle_t, device), PTR(struct WMTTextureInfo *, info))) \
  R(MTLBuffer_newTexture, obj_handle_t, (VAL(obj_handle_t, buffer), PTR(struct WMTTextureInfo *, info), VAL(uint64_t, offset), VAL(uint64_t, bytes_per_row))) \
  R(MTLTexture_newTextureView, obj_handle_t, (VAL(obj_handle_t, texture), VAL(enum WMTPixelFormat, format), VAL(enum WMTTextureType, texture_type), VAL(uint16_t, level_start), VAL(uint16_t, level_count), VAL(uint16_t, slice_start), VAL(uint16_t, slice_count), VAL(struct WMTTextureSwizzleChannels, swizzle), PTR(uint64_t *, out_gpu_resource_id))) \
  R(MTLDevice_minimumLinearTextureAlignmentForPixelFormat, uint64_t, (VAL(obj_handle_t, device), VAL(enum WMTPixelFormat, format))) \
  R(MTLDevice_newLibrary, obj_handle_t, (VAL(obj_handle_t, device), VAL(obj_handle_t, data), PTR(obj_handle_t *, err_out))) \
  R(MTLLibrary_newFunction, obj_handle_t, (VAL(obj_handle_t, library), PTR(const char *, name))) \
  R(NSString_lengthOfBytesUsingEncoding, uint64_t, (VAL(obj_handle_t, str), VAL(enum WMTStringEncoding, encoding))) \
  R(NSObject_description, obj_handle_t, (VAL(obj_handle_t, nserror))) \
  R(MTLDevice_newComputePipelineState, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTComputePipelineInfo *, info), PTR(obj_handle_t *, err_out))) \
  R(MTLCommandBuffer_blitCommandEncoder, obj_handle_t, (VAL(obj_handle_t, cmdbuf))) \
  R(MTLCommandBuffer_computeCommandEncoder, obj_handle_t, (VAL(obj_handle_t, cmdbuf), VAL(bool, concurrent))) \
  R(MTLCommandBuffer_renderCommandEncoder, obj_handle_t, (VAL(obj_handle_t, cmdbuf), PTR(struct WMTRenderPassInfo *, info))) \
  D(MTLCommandEncoder_endEncoding, (VAL(obj_handle_t, encoder))) \
  R(MTLDevice_newRenderPipelineState, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTRenderPipelineInfo *, info), PTR(obj_handle_t *, err_out))) \
  R(MTLDevice_newMeshRenderPipelineState, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTMeshRenderPipelineInfo *, info), PTR(obj_handle_t *, err_out))) \
  D(MTLBlitCommandEncoder_encodeCommands, (VAL(obj_handle_t, encoder), PTR(const struct wmtcmd_base *, cmd_head))) \
  D(MTLComputeCommandEncoder_encodeCommands, (VAL(obj_handle_t, encoder), PTR(const struct wmtcmd_base *, cmd_head))) \
  D(MTLRenderCommandEncoder_encodeCommands, (VAL(obj_handle_t, encoder), PTR(const struct wmtcmd_base *, cmd_head))) \
  R(MTLTexture_pixelFormat, enum WMTPixelFormat, (VAL(obj_handle_t, texture))) \
  R(MTLTexture_width, uint64_t, (VAL(obj_handle_t, texture))) \
  R(MTLTexture_height, uint64_t, (VAL(obj_handle_t, texture))) \
  R(MTLTexture_depth, uint64_t, (VAL(obj_handle_t, texture))) \
  R(MTLTexture_arrayLength, uint64_t, (VAL(obj_handle_t, texture))) \
  R(MTLTexture_mipmapLevelCount, uint64_t, (VAL(obj_handle_t, texture))) \
  D(MTLTexture_replaceRegion, (VAL(obj_handle_t, texture), VAL(struct WMTOrigin, origin), VAL(struct WMTSize, size), VAL(uint64_t, level), VAL(uint64_t, slice), VAL(struct WMTMemoryPointer, data), VAL(uint64_t, bytes_per_row), VAL(uint64_t, bytes_per_image))) \
  D(MTLBuffer_didModifyRange, (VAL(obj_handle_t, buffer), VAL(uint64_t, start), VAL(uint64_t, length))) \
  D(MTLCommandBuffer_presentDrawable, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, drawable))) \
  D(MTLCommandBuffer_presentDrawableAfterMinimumDuration, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, drawable), VAL(double, after))) \
  R(MTLDevice_supportsFamily, bool, (VAL(obj_handle_t, device), VAL(enum WMTGPUFamily, gpu_family))) \
  R(MTLDevice_supportsBCTextureCompression, bool, (VAL(obj_handle_t, device))) \
  R(MTLDevice_supportsTextureSampleCount, bool, (VAL(obj_handle_t, device), VAL(uint8_t, sample_count))) \
  R(MTLDevice_hasUnifiedMemory, bool, (VAL(obj_handle_t, device))) \
  R(MTLCaptureManager_sharedCaptureManager, obj_handle_t, ()) \
  R(MTLCaptureManager_startCapture, bool, (VAL(obj_handle_t, mgr), PTR(struct WMTCaptureInfo *, info))) \
  D(MTLCaptureManager_stopCapture, (VAL(obj_handle_t, mgr))) \
  R(MTLDevice_newTemporalScaler, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTFXTemporalScalerInfo *, info), VAL(bool, metal4))) \
  R(MTLDevice_newSpatialScaler, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTFXSpatialScalerInfo *, info), VAL(bool, metal4))) \
  D(MTLCommandBuffer_encodeTemporalScale, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, scaler), VAL(obj_handle_t, color), VAL(obj_handle_t, output), VAL(obj_handle_t, depth), VAL(obj_handle_t, motion), VAL(obj_handle_t, exposure), VAL(obj_handle_t, reactive), VAL(obj_handle_t, fence), PTR(const struct WMTFXTemporalScalerProps *, props), VAL(bool, metal4))) \
  D(MTLCommandBuffer_encodeSpatialScale, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, scaler), VAL(obj_handle_t, color), VAL(obj_handle_t, output), VAL(obj_handle_t, fence), VAL(uint32_t, content_width), VAL(uint32_t, content_height), VAL(bool, metal4))) \
  R(NSString_string, obj_handle_t, (PTR(const char *, data), VAL(enum WMTStringEncoding, encoding))) \
  R(NSString_alloc_init, obj_handle_t, (PTR(const char *, data), VAL(enum WMTStringEncoding, encoding))) \
  R(DeveloperHUDProperties_instance, obj_handle_t, ()) \
  R(DeveloperHUDProperties_addLabel, bool, (VAL(obj_handle_t, obj), VAL(obj_handle_t, label), VAL(obj_handle_t, after))) \
  D(DeveloperHUDProperties_updateLabel, (VAL(obj_handle_t, obj), VAL(obj_handle_t, label), VAL(obj_handle_t, value))) \
  D(DeveloperHUDProperties_remove, (VAL(obj_handle_t, obj), VAL(obj_handle_t, label))) \
  R(MetalDrawable_texture, obj_handle_t, (VAL(obj_handle_t, drawable))) \
  R(MetalLayer_nextDrawable, obj_handle_t, (VAL(obj_handle_t, layer))) \
  R(MTLDevice_supportsFXSpatialScaler, bool, (VAL(obj_handle_t, device))) \
  R(MTLDevice_supportsFXTemporalScaler, bool, (VAL(obj_handle_t, device))) \
  D(MetalLayer_setProps, (VAL(obj_handle_t, layer), PTR(const struct WMTLayerProps *, props))) \
  D(MetalLayer_getProps, (VAL(obj_handle_t, layer), PTR(struct WMTLayerProps *, props))) \
  R(CreateMetalViewFromHWND, obj_handle_t, (PTR(intptr_t, hwnd), PTR(const struct WMTWindowPlacement *, placement), VAL(obj_handle_t, device), PTR(obj_handle_t *, layer))) \
  D(ReleaseMetalView, (VAL(obj_handle_t, view))) \
  T(SM50Initialize) \
  T(SM50Destroy) \
  T(SM50Compile) \
  T(SM50GetCompiledBitcode) \
  T(SM50DestroyBitcode) \
  T(SM50GetErrorMessage) \
  T(SM50FreeError) \
  T(SM50CompileGeometryPipelineVertex) \
  T(SM50CompileGeometryPipelineGeometry) \
  T(SM50CompileRayDispatcher) \
  T(SM50CompileTessellationPipelineHull) \
  T(SM50CompileTessellationPipelineDomain) \
  D(MTLCommandEncoder_setLabel, (VAL(obj_handle_t, encoder), VAL(obj_handle_t, label))) \
  D(MTLDevice_setShouldMaximizeConcurrentCompilation, (VAL(obj_handle_t, device), VAL(bool, value))) \
  T(SM50GetArgumentsInfo) \
  R(MTLCommandBuffer_error, obj_handle_t, (VAL(obj_handle_t, cmdbuf))) \
  R(MTLCommandBuffer_logs, obj_handle_t, (VAL(obj_handle_t, cmdbuf))) \
  R(MTLLogContainer_enumerate, uint64_t, (VAL(obj_handle_t, logs), VAL(uint64_t, start), VAL(uint64_t, buffer_size), PTR(obj_handle_t *, buffer))) \
  R(CGColorSpace_checkColorSpaceSupported, bool, (VAL(enum WMTColorSpace, colorspace))) \
  R(MetalLayer_setColorSpace, bool, (VAL(obj_handle_t, layer), VAL(enum WMTColorSpace, colorspace))) \
  R(WMTGetPrimaryDisplayId, uint32_t, ()) \
  R(WMTGetSecondaryDisplayId, uint32_t, ()) \
  R(WMTGetDisplayId, uint32_t, (VAL(uint32_t, number))) \
  D(WMTGetDisplayDescription, (VAL(uint32_t, display_id), PTR(struct WMTDisplayDescription *, desc))) \
  R(WMTGetDisplayGeneration, uint64_t, ()) \
  R(MTLLibrary_newFunctionWithConstants, obj_handle_t, (VAL(obj_handle_t, library), PTR(const char *, name), PTR(const struct WMTFunctionConstant *, constants), VAL(uint32_t, num_constants), PTR(obj_handle_t *, err_out))) \
  R(WMTQueryDisplaySetting, bool, (VAL(uint32_t, display_id), PTR(enum WMTColorSpace *, colorspace), PTR(struct WMTHDRMetadata *, metadata))) \
  D(WMTUpdateDisplaySetting, (VAL(uint32_t, display_id), VAL(enum WMTColorSpace, colorspace), PTR(const struct WMTHDRMetadata *, metadata))) \
  D(WMTQueryDisplaySettingForLayer, (VAL(obj_handle_t, layer), PTR(uint64_t *, version), PTR(enum WMTColorSpace *, colorspace), PTR(struct WMTHDRMetadata *, metadata), PTR(struct WMTEDRValue *, edr_value))) \
  D(MTLCommandBuffer_encodeWaitForEvent, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  D(MTLSharedEvent_signalValue, (VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  D(MTLSharedEvent_setWin32EventAtValue, (VAL(obj_handle_t, event), VAL(obj_handle_t, shared_event_listener), PTR(void *, nt_event_handle), VAL(uint64_t, at_value), VAL(bool, reference))) \
  R(MTLDevice_newFence, obj_handle_t, (VAL(obj_handle_t, device))) \
  R(MTLDevice_newEvent, obj_handle_t, (VAL(obj_handle_t, device))) \
  D(MTLBuffer_updateContents, (VAL(obj_handle_t, buffer), VAL(uint64_t, offset), VAL(struct WMTConstMemoryPointer, data), VAL(uint64_t, length))) \
  R(SharedEventListener_create, obj_handle_t, ()) \
  D(SharedEventListener_start, (VAL(obj_handle_t, shared_event_listener))) \
  D(SharedEventListener_destroy, (VAL(obj_handle_t, shared_event_listener))) \
  D(WMTGetOSVersion, (PTR(uint64_t *, major), PTR(uint64_t *, minor), PTR(uint64_t *, patch))) \
  R(MTLDevice_newBinaryArchive, obj_handle_t, (VAL(obj_handle_t, device), PTR(const char *, url), PTR(obj_handle_t *, err_out))) \
  X(MTLBinaryArchive_serialize) \
  R(DispatchData_alloc_init, obj_handle_t, (VAL(uint64_t, native_ptr), VAL(uint64_t, length))) \
  R(CacheReader_alloc_init, obj_handle_t, (PTR(const char *, path), VAL(uint64_t, version))) \
  R(CacheReader_get, obj_handle_t, (VAL(obj_handle_t, reader), PTR(const void *, key), VAL(uint64_t, length))) \
  R(CacheWriter_alloc_init, obj_handle_t, (PTR(const char *, path), VAL(uint64_t, version))) \
  D(CacheWriter_set, (VAL(obj_handle_t, writer), PTR(const void *, key), VAL(uint64_t, key_length), VAL(obj_handle_t, value))) \
  R(WMTSetMetalShaderCachePath, bool, (PTR(const char *, path))) \
  R(MTLDevice_newSharedTexture, obj_handle_t, (VAL(obj_handle_t, device), PTR(struct WMTTextureInfo *, info))) \
  R(WMTBootstrapRegister, bool, (PTR(const char *, name), VAL(obj_handle_t, object), VAL(mach_port_t, mach_port))) \
  R(WMTBootstrapLookUp, bool, (PTR(const char *, name), PTR(mach_port_t *, mach_port))) \
  R(MTLSharedEvent_createMachPort, mach_port_t, (VAL(obj_handle_t, event))) \
  R(MTLDevice_newSharedEventWithMachPort, obj_handle_t, (VAL(obj_handle_t, device), VAL(mach_port_t, mach_port))) \
  R(MTLDevice_registryID, uint64_t, (VAL(obj_handle_t, device))) \
  R(MTLSharedEvent_waitUntilSignaledValue, bool, (VAL(obj_handle_t, event), VAL(uint64_t, value), VAL(uint64_t, timeout))) \
  R(MTLCounterSampleBuffer_newTimestampBuffer, obj_handle_t, (VAL(obj_handle_t, device), VAL(uint32_t, sample_count), VAL(bool, shared))) \
  D(MTLCounterSampleBuffer_resolveCounterRange, (VAL(obj_handle_t, sample_buffer), VAL(uint32_t, start), VAL(uint32_t, len), PTR(void *, data_out), VAL(uint64_t, data_length))) \
  R(MTLCommandBuffer_blitCommandEncoderWithSampleBuffers, obj_handle_t, (VAL(obj_handle_t, cmdbuf), PTR(struct WMTSampleBufferAttachmentInfo *, sample_buffer_attachments), VAL(uint64_t, num_sample_buffer_attachments))) \
  R(MTLCommandBuffer_property, uint64_t, (VAL(obj_handle_t, cmdbuf), VAL(enum WMTCommandBufferProperty, prop))) \
  R(MTLDevice_newTileRenderPipelineState, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTTileRenderPipelineInfo *, info), PTR(obj_handle_t *, err_out))) \
  R(MTLDevice_newResidencySet, obj_handle_t, (VAL(obj_handle_t, device), VAL(uint64_t, init_capacity), PTR(obj_handle_t *, err_out))) \
  D(MTLResidencySet_addAllocations, (VAL(obj_handle_t, residency_set), PTR(const obj_handle_t *, allocations), VAL(uint64_t, count))) \
  D(MTLResidencySet_removeAllocations, (VAL(obj_handle_t, residency_set), PTR(const obj_handle_t *, allocations), VAL(uint64_t, count))) \
  D(MTLResidencySet_removeAllAllocations, (VAL(obj_handle_t, residency_set))) \
  D(MTLResidencySet_commit, (VAL(obj_handle_t, residency_set))) \
  D(MTLCommandQueue_addResidencySet, (VAL(obj_handle_t, queue), VAL(obj_handle_t, residency_set))) \
  R(MTLDevice_newHeap, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTHeapInfo *, info))) \
  R(MTLDevice_heapBufferSizeAndAlign, struct WMTSizeAndAlign, (VAL(obj_handle_t, device), VAL(uint64_t, length), VAL(enum WMTResourceOptions, options))) \
  R(MTLDevice_heapTextureSizeAndAlign, struct WMTSizeAndAlign, (VAL(obj_handle_t, device), PTR(struct WMTTextureInfo *, info))) \
  R(MTLHeap_newBuffer, obj_handle_t, (VAL(obj_handle_t, heap), PTR(struct WMTBufferInfo *, info), VAL(uint64_t, offset))) \
  R(MTLHeap_newTexture, obj_handle_t, (VAL(obj_handle_t, heap), PTR(struct WMTTextureInfo *, info), VAL(uint64_t, offset))) \
  R(MTLDevice_newIndirectCommandBuffer, obj_handle_t, (VAL(obj_handle_t, device), PTR(struct WMTIndirectCommandBufferInfo *, info), VAL(uint64_t, max_count), VAL(enum WMTResourceOptions, options))) \
  R(MTLDevice_newLibraryWithSource, obj_handle_t, (VAL(obj_handle_t, device), PTR(const char *, source), VAL(uint64_t, length), PTR(obj_handle_t *, err_out))) \
  D(MTLTexture_getBytes, (VAL(obj_handle_t, texture), VAL(struct WMTOrigin, origin), VAL(struct WMTSize, size), VAL(uint64_t, level), VAL(uint64_t, slice), VAL(struct WMTMemoryPointer, data), VAL(uint64_t, bytes_per_row), VAL(uint64_t, bytes_per_image))) \
  D(MTLDevice_sampleTimestamps, (VAL(obj_handle_t, device), PTR(uint64_t *, cpu_timestamp), PTR(uint64_t *, gpu_timestamp))) \
  R(MTLComputePipelineState_threadExecutionWidth, uint64_t, (VAL(obj_handle_t, pipeline))) \
  R(MTLDevice_gpuCoreCount, uint64_t, (VAL(obj_handle_t, device))) \
  R(MTLDevice_supportsPlacementSparse, bool, (VAL(obj_handle_t, device))) \
  R(MTLDevice_sparseTileSizeInBytes, uint64_t, (VAL(obj_handle_t, device), VAL(enum WMTSparsePageSize, page_size))) \
  R(MTLDevice_sparseTileSize, struct WMTSize, (VAL(obj_handle_t, device), VAL(enum WMTTextureType, type), VAL(enum WMTPixelFormat, format), VAL(uint32_t, sample_count), VAL(enum WMTSparsePageSize, page_size))) \
  R(MTLDevice_newPlacementSparseBuffer, obj_handle_t, (VAL(obj_handle_t, device), VAL(uint64_t, length), VAL(enum WMTResourceOptions, options), VAL(enum WMTSparsePageSize, page_size), PTR(uint64_t *, gpu_address))) \
  D(MTLTexture_sparseTail, (VAL(obj_handle_t, texture), PTR(uint64_t *, first_mip), PTR(uint64_t *, bytes))) \
  R(MTLDevice_newMTL4CommandQueue, obj_handle_t, (VAL(obj_handle_t, device))) \
  D(MTL4CommandQueue_updateMappings, (VAL(obj_handle_t, queue), VAL(obj_handle_t, resource), VAL(bool, texture), VAL(obj_handle_t, heap), PTR(const void *, operations), VAL(uint64_t, count))) \
  D(MTL4CommandQueue_copyMappings, (VAL(obj_handle_t, queue), VAL(obj_handle_t, source), VAL(obj_handle_t, destination), VAL(bool, texture), PTR(const void *, operations), VAL(uint64_t, count))) \
  D(MTL4CommandQueue_signalEvent, (VAL(obj_handle_t, queue), VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  D(MTL4CommandQueue_event, (VAL(obj_handle_t, queue), VAL(obj_handle_t, event), VAL(uint64_t, value), VAL(bool, wait))) \
  D(MTLDevice_accelerationStructureSizes, (VAL(obj_handle_t, device), PTR(struct WMTAccelerationStructureInfo *, info))) \
  R(MTLDevice_newAccelerationStructure, obj_handle_t, (VAL(obj_handle_t, device), VAL(uint64_t, size), PTR(uint64_t *, gpu_resource_id))) \
  R(MTLCommandBuffer_accelerationStructureCommandEncoder, obj_handle_t, (VAL(obj_handle_t, cmdbuf))) \
  D(MTLAccelerationStructureCommandEncoder_encodeCommands, (VAL(obj_handle_t, encoder), PTR(const struct wmtcmd_base *, cmd_head))) \
  R(MTLDevice_newLinkedComputePipelineState, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTLinkedComputePipelineInfo *, info), PTR(obj_handle_t *, err_out))) \
  R(MTLComputePipelineState_newVisibleFunctionTable, obj_handle_t, (VAL(obj_handle_t, pso), PTR(const obj_handle_t *, functions), VAL(uint64_t, function_count))) \
  T(SM50GetRayShader) \
  R(MetalView_setPlacement, bool, (VAL(obj_handle_t, view), PTR(const struct WMTWindowPlacement *, placement))) \
  R(MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid, uint64_t, (VAL(obj_handle_t, pipeline))) \
  R(MTLCommandBuffer_sampledCommandEncoder, obj_handle_t, (VAL(obj_handle_t, cmdbuf), VAL(enum WMTSampledEncoder, type), PTR(const struct WMTSampleBufferAttachmentInfo *, samples), PTR(const struct WMTRenderPassInfo *, render_info))) \
  R(WMTDiagWrite, uint32_t, (PTR(const char *, directory), PTR(const char *, lines), VAL(uint64_t, length))) \
  R(DispatchData_getBytes, uint64_t, (VAL(obj_handle_t, data), PTR(void *, buffer), VAL(uint64_t, size))) \
  R(MTLComputePipelineState_maxTotalThreadsPerThreadgroup, uint64_t, (VAL(obj_handle_t, pipeline))) \
  R(MTLDevice_supports32BitFloatFiltering, bool, (VAL(obj_handle_t, device))) \
  R(MTLDevice_maxArgumentBufferSamplerCount, uint64_t, (VAL(obj_handle_t, device))) \
  R(MTLDevice_supports32BitMSAA, bool, (VAL(obj_handle_t, device))) \
  R(WMTPresentStatistics_new, obj_handle_t, ()) \
  D(MetalDrawable_countPresent, (VAL(obj_handle_t, drawable), VAL(obj_handle_t, statistics), VAL(uint64_t, number))) \
  D(WMTPresentStatistics_get, (VAL(obj_handle_t, statistics), PTR(struct WMTPresentStatistics *, out))) \
  R(WMTGPUStatistics, uint64_t, (VAL(obj_handle_t, device), PTR(char *, buffer), VAL(uint64_t, size))) \
  D(MTLCommandBuffer_pushDebugGroup, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, name))) \
  D(MTLCommandBuffer_popDebugGroup, (VAL(obj_handle_t, cmdbuf))) \
  X(WMTFlightWrite) \
  R(MTL4CommandBuffer_new, obj_handle_t, (VAL(obj_handle_t, queue), VAL(obj_handle_t, fence), VAL(obj_handle_t, event), VAL(uint64_t, value), VAL(struct WMTMetal4BindingLayout, bindings))) \
  R(MTL4CommandBuffer_encoder, obj_handle_t, (VAL(obj_handle_t, buffer), VAL(enum WMTMetal4Stream, kind), PTR(const struct WMTRenderPassInfo *, render), PTR(struct WMTSampleBufferAttachmentInfo *, samples))) \
  D(MTL4CommandEncoder_encodeCommands, (VAL(obj_handle_t, encoder), VAL(enum WMTMetal4Stream, kind), PTR(const struct wmtcmd_base *, head))) \
  D(MTL4CommandEncoder_endEncoding, (VAL(obj_handle_t, encoder), VAL(bool, segment))) \
  D(MTL4CommandBuffer_commit, (VAL(obj_handle_t, buffer), VAL(obj_handle_t, tiles))) \
  R(MTL4CommandBuffer_feedback, struct WMTMetal4Feedback, (VAL(obj_handle_t, buffer))) \
  D(MTL4CommandBuffer_waitUntilCompleted, (VAL(obj_handle_t, buffer))) \
  R(MTL4CounterHeap_new, obj_handle_t, (VAL(obj_handle_t, device), VAL(uint64_t, count))) \
  R(MTLDevice_queryTimestampFrequency, uint64_t, (VAL(obj_handle_t, device))) \
  D(MTL4CommandBuffer_present, (VAL(obj_handle_t, buffer), VAL(obj_handle_t, drawable), VAL(double, after))) \
  D(MTL4CommandBuffer_waitForEvent, (VAL(obj_handle_t, buffer), VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  R(MTLDevice_supportsShaderBarycentricCoordinates, bool, (VAL(obj_handle_t, device))) \
  R(WMTTraceWrite, bool, (PTR(const char *, directory), PTR(const char *, lines), VAL(uint64_t, length), VAL(bool, encoder_errors), VAL(bool, memory_samples))) \
  D(MTL4CommandBuffer_orderAliases, (VAL(obj_handle_t, buffer), VAL(bool, inside))) \
  D(MTL4CommandBuffer_waitForGPU, (VAL(obj_handle_t, buffer))) \
  D(WMTBootstrapKeep, (PTR(const char *, name), VAL(obj_handle_t, object))) \
  R(MTLDevice_supportsSamplerReduction, bool, (VAL(obj_handle_t, device))) \
  D(MTLCommandBuffer_waitUntilSignaled, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  R(MTLDevice_newDenoisedScaler, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTFXDenoisedScalerInfo *, info), VAL(bool, metal4))) \
  D(MTLCommandBuffer_encodeDenoisedScale, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, scaler), PTR(const struct WMTFXDenoisedScaleArgs *, args), VAL(bool, metal4))) \
  R(MTLDevice_supportsFXDenoisedScaler, bool, (VAL(obj_handle_t, device), VAL(bool, metal4))) \
  R(MTLComputePipelineState_staticThreadgroupMemoryLength, uint64_t, (VAL(obj_handle_t, pipeline))) \
  R(MTLDevice_maxThreadgroupMemoryLength, uint64_t, (VAL(obj_handle_t, device))) \
  R(MTLDevice_maxThreadsPerThreadgroup, uint64_t, (VAL(obj_handle_t, device))) \
  R(MTLDevice_sparseTailHolds, bool, (VAL(obj_handle_t, device), PTR(const struct WMTTextureInfo *, info), VAL(uint32_t, block_width), VAL(uint32_t, block_height), VAL(uint32_t, block_bytes), PTR(uint64_t *, first_mip), PTR(uint64_t *, bytes))) \
  R(MTLDevice_sparseResidencyInTiles, bool, (VAL(obj_handle_t, device))) \
  R(MTLBinaryArchive_add, bool, (VAL(obj_handle_t, archive), VAL(obj_handle_t, pipeline))) \
  R(WMTRemoveOtherVersions, obj_handle_t, (PTR(const char *, stem), PTR(const char *, kept))) \
  D(WMTGetMemoryState, (PTR(uint64_t *, pressure), PTR(uint64_t *, available))) \
  D(MTLResidencySet_requestResidency, (VAL(obj_handle_t, residency_set))) \
  D(MTLDevice_temporalScalerSupport, (VAL(obj_handle_t, device), PTR(struct WMTFXTemporalScalerSupport *, support))) \
  R(MTLDevice_newFrameInterpolator, obj_handle_t, (VAL(obj_handle_t, device), PTR(const struct WMTFXFrameInterpolatorInfo *, info), VAL(bool, metal4))) \
  D(MTLCommandBuffer_encodeFrameInterpolation, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, interpolator), PTR(const struct WMTFXFrameInterpolateArgs *, args), VAL(bool, metal4))) \
  R(MetalView_isOccluded, bool, (VAL(obj_handle_t, view))) \
  R(MetalView_waitUntilVisible, bool, (VAL(obj_handle_t, view), VAL(uint32_t, timeout_ms))) \
  R(WMTSetThreadQoS, bool, (VAL(uint32_t, level))) \
  D(MTL4CommandBuffer_encodeComputePass, (VAL(obj_handle_t, buffer), PTR(struct WMTSampleBufferAttachmentInfo *, samples), PTR(const struct WMTConstMemoryPointer *, heads), PTR(const uint32_t *, kinds), VAL(uint32_t, count), VAL(bool, segment))) \
  R(MTL4CommandQueue_feedback, struct WMTMetal4QueueFeedback, (VAL(obj_handle_t, queue))) \
  R(MTLDevice_maxBufferLength, uint64_t, (VAL(obj_handle_t, device))) \
  R(DispatchData_takeBitcode, obj_handle_t, (VAL(uint64_t, bitcode))) \
  R(MTLDevice_newSharedBufferWithBytes, obj_handle_t, (VAL(obj_handle_t, device), PTR(const void *, bytes), VAL(uint64_t, length))) \
  D(WMTWaitForCPUValue, (PTR(const void *, address), VAL(uint64_t, value))) \
  D(WMTWakeCPUWaiters, (PTR(const void *, address))) \
  D(WMTGetScreenTiming, (VAL(obj_handle_t, view), PTR(struct WMTScreenTiming *, timing))) \
  D(CacheWriter_indexArchive, (VAL(obj_handle_t, writer), PTR(const void *, keys), VAL(uint64_t, stride), VAL(uint64_t, count), VAL(uint64_t, file))) \
  R(MTLResource_allocatedSize, uint64_t, (VAL(obj_handle_t, resource))) \
  D(MTLCommandBuffer_commitSignaling, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  D(MTL4CommandBuffer_encodeRenderPass, (VAL(obj_handle_t, buffer), PTR(const struct WMTRenderPassInfo *, render), PTR(struct WMTSampleBufferAttachmentInfo *, samples), PTR(const struct wmtcmd_render_nop *, commands), VAL(obj_handle_t, update))) \
  D(MTL4CommandQueue_agePools, (VAL(obj_handle_t, queue), VAL(bool, drain))) \
  R(WMTDiagNow, uint64_t, ()) \
  X(CacheWriter_finish) \
  D(MTLCommandBuffer_useResidencySet, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, set))) \
  D(MTLCommandQueue_removeResidencySet, (VAL(obj_handle_t, queue), VAL(obj_handle_t, set))) \
  D(MTLCommandBuffer_commitAndSignal, (VAL(obj_handle_t, cmdbuf), VAL(obj_handle_t, event), VAL(uint64_t, value))) \
  D(MTL4CommandBuffer_commitAndSignal, (VAL(obj_handle_t, buffer))) \
  R(MTL4CommandBuffer_commitSegment, struct WMTMetal4Segment, (VAL(obj_handle_t, buffer))) \
  D(MTLCommandBuffer_encodeComputePass, (PTR(struct WMTComputePassInfo *, pass))) \
  D(MTLCommandBuffer_encodeRenderPass, (VAL(obj_handle_t, buffer), PTR(const struct WMTRenderPassInfo *, render), PTR(struct WMTSampleBufferAttachmentInfo *, samples), PTR(const struct wmtcmd_render_nop *, commands), VAL(obj_handle_t, update)))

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

#define WMT_DECL_VAL(type, name) type name
#define WMT_DECL_PTR(type, name) type name
#define WMT_DECL_EMPTY void

#define WMT_UNIX_CALL_CODE(name, ...) WMTUnix_##name,
enum WMTUnixCall {
  WMT_UNIX_CALLS(WMT_UNIX_CALL_CODE, WMT_UNIX_CALL_CODE, WMT_UNIX_CALL_CODE, WMT_UNIX_CALL_CODE) WMTUnixCallCount
};
#undef WMT_UNIX_CALL_CODE

#endif
