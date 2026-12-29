#ifndef __WINEMETAL_CALLS_H
#define __WINEMETAL_CALLS_H

#define WMT_RENDER_PASS(D, call, encode)                                                                               \
  D(call, render_pass,                                                                                                 \
      (obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,     \
       const struct wmtcmd_render_nop *commands, obj_handle_t update),                                                 \
      (buffer, {render}, {samples}, {commands}, update), encode(params))

// the bridge's calls, in their unix call code order: X(name) for the unix side's _name, T(name) for an airconv call
// with its own 32-bit thunk (thunk_name and thunk32_name). a call whose block is a generic one is made whole from its
// entry, its declaration, thunk and unpacker: G(name, type, block, (parameters), (inputs), unix) returns `unix` as
// the block's ret, D(name, block, (parameters), (inputs), unix) does `unix`, which reads the block as `params`. a new
// call goes at the end
#define WMT_UNIX_CALLS(X, T, G, D)                                                                                     \
  X(NSObject_retain)                                                                                                   \
  X(NSObject_release)                                                                                                  \
  G(NSArray_object, obj_handle_t, obj_uint64_obj_ret, (obj_handle_t array, uint64_t index), (array, index),            \
      [(NSArray *)params->handle objectAtIndex:params->arg])                                                           \
  G(NSArray_count, uint64_t, obj_uint64_ret, (obj_handle_t array), (array), [(NSArray *)params->handle count])         \
  X(MTLCopyAllDevices)                                                                                                 \
  G(MTLDevice_recommendedMaxWorkingSetSize, uint64_t, obj_uint64_ret, (obj_handle_t device), (device),                 \
      [(id<MTLDevice>)params->handle recommendedMaxWorkingSetSize])                                                    \
  G(MTLDevice_currentAllocatedSize, uint64_t, obj_uint64_ret, (obj_handle_t device), (device),                         \
      [(id<MTLDevice>)params->handle currentAllocatedSize])                                                            \
  G(MTLDevice_name, obj_handle_t, obj_obj_ret, (obj_handle_t device), (device), [(id<MTLDevice>)params->handle name])  \
  X(NSString_getCString)                                                                                               \
  X(MTLDevice_newCommandQueue)                                                                                         \
  G(NSAutoreleasePool_alloc_init, obj_handle_t, obj_ret, (), (), [[NSAutoreleasePool alloc] init])                     \
  X(MTLCommandQueue_commandBuffer)                                                                                     \
  D(MTLCommandBuffer_commit, obj_noret, (obj_handle_t cmdbuf), (cmdbuf),                                               \
      [(id<MTLCommandBuffer>)params->handle commit])                                                                   \
  D(MTLCommandBuffer_waitUntilCompleted, obj_noret, (obj_handle_t cmdbuf), (cmdbuf),                                   \
      [(id<MTLCommandBuffer>)params->handle waitUntilCompleted])                                                       \
  G(MTLCommandBuffer_status, enum WMTCommandBufferStatus, obj_uint64_ret, (obj_handle_t cmdbuf), (cmdbuf),             \
      [(id<MTLCommandBuffer>)params->handle status])                                                                   \
  X(MTLDevice_newSharedEvent)                                                                                          \
  G(MTLSharedEvent_signaledValue, uint64_t, obj_uint64_ret, (obj_handle_t event), (event),                             \
      [(id<MTLSharedEvent>)params->handle signaledValue])                                                              \
  D(MTLCommandBuffer_encodeSignalEvent, obj_obj_uint64_noret,                                                          \
      (obj_handle_t cmdbuf, obj_handle_t event, uint64_t value), (cmdbuf, event, value),                               \
      [(id<MTLCommandBuffer>)params->handle encodeSignalEvent:(id<MTLSharedEvent>)params->arg0 value:params->arg1])    \
  X(MTLDevice_newBuffer)                                                                                               \
  X(MTLDevice_newSamplerState)                                                                                         \
  X(MTLDevice_newDepthStencilState)                                                                                    \
  X(MTLDevice_newTexture)                                                                                              \
  X(MTLBuffer_newTexture)                                                                                              \
  X(MTLTexture_newTextureView)                                                                                         \
  G(MTLDevice_minimumLinearTextureAlignmentForPixelFormat, uint64_t, obj_uint64_uint64_ret,                            \
      (obj_handle_t device, enum WMTPixelFormat format), (device, format),                                             \
      [(id<MTLDevice>)params->handle minimumLinearTextureAlignmentForPixelFormat:to_metal_pixel_format(params->arg)])  \
  X(MTLDevice_newLibrary)                                                                                              \
  X(MTLLibrary_newFunction)                                                                                            \
  G(NSString_lengthOfBytesUsingEncoding, uint64_t, obj_uint64_uint64_ret,                                              \
      (obj_handle_t str, enum WMTStringEncoding encoding), (.handle = str, .arg = (uint64_t)(encoding)),               \
      (uint64_t)[(NSString *)params->handle lengthOfBytesUsingEncoding:(NSStringEncoding)params->arg])                 \
  G(NSObject_description, obj_handle_t, obj_obj_ret, (obj_handle_t nserror), (nserror),                                \
      [(NSObject *)params->handle description])                                                                        \
  X(MTLDevice_newComputePipelineState)                                                                                 \
  G(MTLCommandBuffer_blitCommandEncoder, obj_handle_t, obj_obj_ret, (obj_handle_t cmdbuf), (cmdbuf),                   \
      [(id<MTLCommandBuffer>)params->handle blitCommandEncoder])                                                       \
  X(MTLCommandBuffer_computeCommandEncoder)                                                                            \
  X(MTLCommandBuffer_renderCommandEncoder)                                                                             \
  D(MTLCommandEncoder_endEncoding, obj_noret, (obj_handle_t encoder), (encoder),                                       \
      [(id<MTLCommandEncoder>)params->handle endEncoding])                                                             \
  X(MTLDevice_newRenderPipelineState)                                                                                  \
  X(MTLDevice_newMeshRenderPipelineState)                                                                              \
  X(MTLBlitCommandEncoder_encodeCommands)                                                                              \
  X(MTLComputeCommandEncoder_encodeCommands)                                                                           \
  X(MTLRenderCommandEncoder_encodeCommands)                                                                            \
  G(MTLTexture_pixelFormat, enum WMTPixelFormat, obj_uint64_ret, (obj_handle_t texture), (.handle = texture),          \
      [(id<MTLTexture>)params->handle pixelFormat])                                                                    \
  G(MTLTexture_width, uint64_t, obj_uint64_ret, (obj_handle_t texture), (texture),                                     \
      [(id<MTLTexture>)params->handle width])                                                                          \
  G(MTLTexture_height, uint64_t, obj_uint64_ret, (obj_handle_t texture), (texture),                                    \
      [(id<MTLTexture>)params->handle height])                                                                         \
  G(MTLTexture_depth, uint64_t, obj_uint64_ret, (obj_handle_t texture), (texture),                                     \
      [(id<MTLTexture>)params->handle depth])                                                                          \
  G(MTLTexture_arrayLength, uint64_t, obj_uint64_ret, (obj_handle_t texture), (texture),                               \
      [(id<MTLTexture>)params->handle arrayLength])                                                                    \
  G(MTLTexture_mipmapLevelCount, uint64_t, obj_uint64_ret, (obj_handle_t texture), (texture),                          \
      [(id<MTLTexture>)params->handle mipmapLevelCount])                                                               \
  X(MTLTexture_replaceRegion)                                                                                          \
  D(MTLBuffer_didModifyRange, obj_uint64_uint64_ret, (obj_handle_t buffer, uint64_t start, uint64_t length),           \
      (.handle = buffer, .arg = start, .ret = length),                                                                 \
      [(id<MTLBuffer>)params->handle didModifyRange:NSMakeRange(params->arg, params->ret)])                            \
  D(MTLCommandBuffer_presentDrawable, obj_obj_noret, (obj_handle_t cmdbuf, obj_handle_t drawable),                     \
      (.handle = cmdbuf, .arg = drawable),                                                                             \
      [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg])                             \
  X(MTLCommandBuffer_presentDrawableAfterMinimumDuration)                                                              \
  G(MTLDevice_supportsFamily, bool, obj_uint64_uint64_ret, (obj_handle_t device, enum WMTGPUFamily gpu_family), \
      (.handle = device, .arg = gpu_family), \
      [(id<MTLDevice>)params->handle supportsFamily:(MTLGPUFamily)params->arg])                                                                                          \
  G(MTLDevice_supportsBCTextureCompression, bool, obj_uint64_ret, (obj_handle_t device), (.handle = device),           \
      [(id<MTLDevice>)params->handle supportsBCTextureCompression])                                                    \
  G(MTLDevice_supportsTextureSampleCount, bool, obj_uint64_uint64_ret, (obj_handle_t device, uint8_t sample_count), \
      (.handle = device, .arg = sample_count), [(id<MTLDevice>)params->handle supportsTextureSampleCount:params->arg])                                                                              \
  G(MTLDevice_hasUnifiedMemory, bool, obj_uint64_ret, (obj_handle_t device), (.handle = device),                       \
      [(id<MTLDevice>)params->handle hasUnifiedMemory])                                                                \
  G(MTLCaptureManager_sharedCaptureManager, obj_handle_t, obj_ret, (), (.ret = NULL_OBJECT_HANDLE),                    \
      [MTLCaptureManager sharedCaptureManager])                                                                        \
  X(MTLCaptureManager_startCapture)                                                                                    \
  D(MTLCaptureManager_stopCapture, obj_noret, (obj_handle_t mgr), (mgr),                                               \
      [(MTLCaptureManager *)params->handle stopCapture])                                                               \
  X(MTLDevice_newTemporalScaler)                                                                                       \
  X(MTLDevice_newSpatialScaler)                                                                                        \
  X(MTLCommandBuffer_encodeTemporalScale)                                                                              \
  X(MTLCommandBuffer_encodeSpatialScale)                                                                               \
  X(NSString_string)                                                                                                   \
  X(NSString_alloc_init)                                                                                               \
  X(DeveloperHUDProperties_instance)                                                                                   \
  X(DeveloperHUDProperties_addLabel)                                                                                   \
  X(DeveloperHUDProperties_updateLabel)                                                                                \
  D(DeveloperHUDProperties_remove, obj_obj_noret, (obj_handle_t obj, obj_handle_t label), (obj, label),                \
      ((void (*)(id, SEL, id))objc_msgSend)((id)params->handle, @selector(remove:), (id)params->arg))                  \
  G(MetalDrawable_texture, obj_handle_t, obj_obj_ret, (obj_handle_t drawable),                                         \
      (.handle = drawable, .ret = NULL_OBJECT_HANDLE), [(id<CAMetalDrawable>)params->handle texture])                  \
  G(MetalLayer_nextDrawable, obj_handle_t, obj_obj_ret, (obj_handle_t layer),                                          \
      (.handle = layer, .ret = NULL_OBJECT_HANDLE), [(CAMetalLayer *)params->handle nextDrawable])                     \
  G(MTLDevice_supportsFXSpatialScaler, bool, obj_uint64_ret, (obj_handle_t device), (.handle = device),                \
      [MTLFXSpatialScalerDescriptor supportsDevice:(id<MTLDevice>)params->handle])                                     \
  G(MTLDevice_supportsFXTemporalScaler, bool, obj_uint64_ret, (obj_handle_t device), (.handle = device),               \
      [MTLFXTemporalScalerDescriptor supportsDevice:(id<MTLDevice>)params->handle])                                    \
  X(MetalLayer_setProps)                                                                                               \
  X(MetalLayer_getProps)                                                                                               \
  X(CreateMetalViewFromHWND)                                                                                           \
  X(ReleaseMetalView)                                                                                                  \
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
  D(MTLCommandEncoder_setLabel, obj_obj_noret, (obj_handle_t encoder, obj_handle_t label), (encoder, label),           \
      [(id<MTLCommandEncoder>)params->handle setLabel:(NSString *)params->arg])                                        \
  D(MTLDevice_setShouldMaximizeConcurrentCompilation, obj_uint64_noret, (obj_handle_t device, bool value),             \
      (device, value), [(id<MTLDevice>)params->handle setShouldMaximizeConcurrentCompilation:(BOOL)params->arg])       \
  T(SM50GetArgumentsInfo)                                                                                              \
  G(MTLCommandBuffer_error, obj_handle_t, obj_obj_ret, (obj_handle_t cmdbuf),                                          \
      (.handle = cmdbuf, .ret = NULL_OBJECT_HANDLE), [(id<MTLCommandBuffer>)params->handle error])                     \
  G(MTLCommandBuffer_logs, obj_handle_t, obj_obj_ret, (obj_handle_t cmdbuf),                                           \
      (.handle = cmdbuf, .ret = NULL_OBJECT_HANDLE), [(id<MTLCommandBuffer>)params->handle logs])                      \
  X(MTLLogContainer_enumerate)                                                                                         \
  X(CGColorSpace_checkColorSpaceSupported)                                                                             \
  X(MetalLayer_setColorSpace)                                                                                          \
  G(WMTGetPrimaryDisplayId, uint32_t, obj_ret, (), (), CGMainDisplayID())                                              \
  X(WMTGetSecondaryDisplayId)                                                                                          \
  X(WMTGetDisplayId)                                                                                                   \
  X(WMTGetDisplayDescription)                                                                                          \
  X(WMTGetDisplayGeneration)                                                                                           \
  X(MTLLibrary_newFunctionWithConstants)                                                                               \
  X(WMTQueryDisplaySetting)                                                                                            \
  X(WMTUpdateDisplaySetting)                                                                                           \
  X(WMTQueryDisplaySettingForLayer)                                                                                    \
  D(MTLCommandBuffer_encodeWaitForEvent, obj_obj_uint64_noret,                                                         \
      (obj_handle_t cmdbuf, obj_handle_t event, uint64_t value), (cmdbuf, event, value),                               \
      [(id<MTLCommandBuffer>)params->handle encodeWaitForEvent:(id<MTLSharedEvent>)params->arg0 value:params->arg1])   \
  D(MTLSharedEvent_signalValue, obj_uint64_noret, (obj_handle_t event, uint64_t value), (event, value),                \
      [(id<MTLSharedEvent>)params->handle setSignaledValue:params->arg])                                               \
  X(MTLSharedEvent_setWin32EventAtValue)                                                                               \
  X(MTLDevice_newFence)                                                                                                \
  X(MTLDevice_newEvent)                                                                                                \
  X(MTLBuffer_updateContents)                                                                                          \
  X(SharedEventListener_create)                                                                                        \
  X(SharedEventListener_start)                                                                                         \
  X(SharedEventListener_destroy)                                                                                       \
  X(WMTGetOSVersion)                                                                                                   \
  X(MTLDevice_newBinaryArchive)                                                                                        \
  X(MTLBinaryArchive_serialize)                                                                                        \
  G(DispatchData_alloc_init, obj_handle_t, obj_uint64_obj_ret, (uint64_t native_ptr, uint64_t length),                 \
      (native_ptr, length), dispatch_data_create((void *)params->handle, params->arg, NULL, NULL))                     \
  X(CacheReader_alloc_init)                                                                                            \
  X(CacheReader_get)                                                                                                   \
  X(CacheWriter_alloc_init)                                                                                            \
  X(CacheWriter_set)                                                                                                   \
  X(WMTSetMetalShaderCachePath)                                                                                        \
  X(MTLDevice_newSharedTexture)                                                                                        \
  X(WMTBootstrapRegister)                                                                                              \
  X(WMTBootstrapLookUp)                                                                                                \
  X(MTLSharedEvent_createMachPort)                                                                                     \
  X(MTLDevice_newSharedEventWithMachPort)                                                                              \
  G(MTLDevice_registryID, uint64_t, obj_uint64_ret, (obj_handle_t device), (device),                                   \
      [(id<MTLDevice>)params->handle registryID])                                                                      \
  X(MTLSharedEvent_waitUntilSignaledValue)                                                                             \
  X(MTLCounterSampleBuffer_newTimestampBuffer)                                                                         \
  X(MTLCounterSampleBuffer_resolveCounterRange)                                                                        \
  X(MTLCommandBuffer_blitCommandEncoderWithSampleBuffers)                                                              \
  X(MTLCommandBuffer_property)                                                                                         \
  X(MTLDevice_newTileRenderPipelineState)                                                                              \
  X(MTLDevice_newResidencySet)                                                                                         \
  X(MTLResidencySet_addAllocations)                                                                                    \
  X(MTLResidencySet_removeAllocations)                                                                                 \
  X(MTLResidencySet_removeAllAllocations)                                                                              \
  X(MTLResidencySet_commit)                                                                                            \
  X(MTLCommandQueue_addResidencySet)                                                                                   \
  X(MTLDevice_newHeap)                                                                                                 \
  X(MTLDevice_heapBufferSizeAndAlign)                                                                                  \
  X(MTLDevice_heapTextureSizeAndAlign)                                                                                 \
  X(MTLHeap_newBuffer)                                                                                                 \
  X(MTLHeap_newTexture)                                                                                                \
  X(MTLDevice_newIndirectCommandBuffer)                                                                                \
  X(MTLDevice_newLibraryWithSource)                                                                                    \
  X(MTLTexture_getBytes)                                                                                               \
  X(MTLDevice_sampleTimestamps)                                                                                        \
  G(MTLComputePipelineState_threadExecutionWidth, uint64_t, obj_uint64_ret, (obj_handle_t pipeline), (pipeline),       \
      [(id<MTLComputePipelineState>)params->handle threadExecutionWidth])                                              \
  X(MTLDevice_gpuCoreCount)                                                                                            \
  X(MTLDevice_supportsPlacementSparse)                                                                                 \
  G(MTLDevice_sparseTileSizeInBytes, uint64_t, obj_uint64_ret,                                                         \
      (obj_handle_t device, enum WMTSparsePageSize page_size), (.handle = device, .ret = page_size),                   \
      [(id<MTLDevice>)params->handle sparseTileSizeInBytesForSparsePageSize:(MTLSparsePageSize)params->ret])           \
  X(MTLDevice_sparseTileSize)                                                                                          \
  X(MTLDevice_newPlacementSparseBuffer)                                                                                \
  X(MTLTexture_sparseTail)                                                                                             \
  X(MTLDevice_newMTL4CommandQueue)                                                                                     \
  X(MTL4CommandQueue_updateMappings)                                                                                   \
  X(MTL4CommandQueue_copyMappings)                                                                                     \
  X(MTL4CommandQueue_signalEvent)                                                                                      \
  X(MTL4CommandQueue_event)                                                                                            \
  X(MTLDevice_accelerationStructureSizes)                                                                              \
  X(MTLDevice_newAccelerationStructure)                                                                                \
  G(MTLCommandBuffer_accelerationStructureCommandEncoder, obj_handle_t, obj_obj_ret, (obj_handle_t cmdbuf), (cmdbuf),  \
      [(id<MTLCommandBuffer>)params->handle accelerationStructureCommandEncoder])                                      \
  X(MTLAccelerationStructureCommandEncoder_encodeCommands)                                                             \
  X(MTLDevice_newLinkedComputePipelineState)                                                                           \
  X(MTLComputePipelineState_newVisibleFunctionTable)                                                                   \
  T(SM50GetRayShader)                                                                                                  \
  X(MetalView_setPlacement)                                                                                            \
  X(MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid)                                                            \
  X(MTLCommandBuffer_sampledCommandEncoder)                                                                            \
  X(WMTDiagWrite)                                                                                                      \
  X(DispatchData_getBytes)                                                                                             \
  G(MTLComputePipelineState_maxTotalThreadsPerThreadgroup, uint64_t, obj_uint64_ret, (obj_handle_t pipeline),          \
      (pipeline), [(id<MTLComputePipelineState>)params->handle maxTotalThreadsPerThreadgroup])                         \
  G(MTLDevice_supports32BitFloatFiltering, bool, obj_uint64_ret, (obj_handle_t device), (device),                      \
      [(id<MTLDevice>)params->handle supports32BitFloatFiltering])                                                     \
  G(MTLDevice_maxArgumentBufferSamplerCount, uint64_t, obj_uint64_ret, (obj_handle_t device), (device), \
      [(id<MTLDevice>)params->handle maxArgumentBufferSamplerCount])                                                                           \
  G(MTLDevice_supports32BitMSAA, bool, obj_uint64_ret, (obj_handle_t device), (device),                                \
      [(id<MTLDevice>)params->handle supports32BitMSAA])                                                               \
  X(WMTPresentStatistics_new)                                                                                          \
  X(MetalDrawable_countPresent)                                                                                        \
  X(WMTPresentStatistics_get)                                                                                          \
  X(WMTGPUStatistics)                                                                                                  \
  D(MTLCommandBuffer_pushDebugGroup, obj_obj_noret, (obj_handle_t cmdbuf, obj_handle_t name), (cmdbuf, name),          \
      [(id<MTLCommandBuffer>)params->handle pushDebugGroup:(NSString *)params->arg])                                   \
  D(MTLCommandBuffer_popDebugGroup, obj_noret, (obj_handle_t cmdbuf), (cmdbuf),                                        \
      [(id<MTLCommandBuffer>)params->handle popDebugGroup])                                                            \
  X(WMTFlightWrite)                                                                                                    \
  X(MTL4CommandBuffer_new)                                                                                             \
  X(MTL4CommandBuffer_encoder)                                                                                         \
  X(MTL4CommandEncoder_encodeCommands)                                                                                 \
  X(MTL4CommandEncoder_endEncoding)                                                                                    \
  X(MTL4CommandBuffer_commit)                                                                                          \
  X(MTL4CommandBuffer_feedback)                                                                                        \
  X(MTL4CommandBuffer_waitUntilCompleted)                                                                              \
  X(MTL4CounterHeap_new)                                                                                               \
  X(MTLDevice_queryTimestampFrequency)                                                                                 \
  X(MTL4CommandBuffer_present)                                                                                         \
  X(MTL4CommandBuffer_waitForEvent)                                                                                    \
  X(MTLDevice_supportsShaderBarycentricCoordinates)                                                                    \
  X(WMTTraceWrite)                                                                                                     \
  X(MTL4CommandBuffer_orderAliases)                                                                                    \
  X(MTL4CommandBuffer_waitForGPU)                                                                                      \
  X(WMTBootstrapKeep)                                                                                                  \
  X(MTLDevice_supportsSamplerReduction)                                                                                \
  X(MTLCommandBuffer_waitUntilSignaled)                                                                                \
  X(MTLDevice_newSpatialScaler4)                                                                                       \
  X(MTL4CommandBuffer_encodeSpatialScale)                                                                              \
  X(MTLDevice_newTemporalScaler4)                                                                                      \
  X(MTL4CommandBuffer_encodeTemporalScale)                                                                             \
  X(MTLDevice_newDenoisedScaler)                                                                                       \
  X(MTLCommandBuffer_encodeDenoisedScale)                                                                              \
  X(MTLDevice_supportsFXDenoisedScaler)                                                                                \
  G(MTLComputePipelineState_staticThreadgroupMemoryLength, uint64_t, obj_uint64_ret, (obj_handle_t pipeline),          \
      (pipeline), [(id<MTLComputePipelineState>)params->handle staticThreadgroupMemoryLength])                         \
  G(MTLDevice_maxThreadgroupMemoryLength, uint64_t, obj_uint64_ret, (obj_handle_t device), (device),                   \
      [(id<MTLDevice>)params->handle maxThreadgroupMemoryLength])                                                      \
  G(MTLDevice_maxThreadsPerThreadgroup, uint64_t, obj_uint64_ret, (obj_handle_t device), (device),                     \
      [(id<MTLDevice>)params->handle maxThreadsPerThreadgroup].width)                                                  \
  X(MTLDevice_sparseTailHolds)                                                                                         \
  X(MTLDevice_sparseResidencyInTiles)                                                                                  \
  X(MTLBinaryArchive_add)                                                                                              \
  X(WMTRemoveOtherVersions)                                                                                            \
  X(WMTGetMemoryState)                                                                                                 \
  X(MTLResidencySet_requestResidency)                                                                                  \
  X(MTLDevice_temporalScalerSupport)                                                                                   \
  X(MTLDevice_newFrameInterpolator)                                                                                    \
  X(MTLCommandBuffer_encodeFrameInterpolation)                                                                         \
  X(MetalView_isOccluded)                                                                                              \
  X(MetalView_waitUntilVisible)                                                                                        \
  X(WMTSetThreadQoS)                                                                                                   \
  X(MTL4CommandBuffer_encodeComputePass)                                                                             \
  X(MTL4CommandQueue_feedback)                                                                                         \
  G(MTLDevice_maxBufferLength, uint64_t, obj_uint64_ret, (obj_handle_t device), (device),                              \
      [(id<MTLDevice>)params->handle maxBufferLength])                                                                \
  G(DispatchData_takeBitcode, obj_handle_t, obj_obj_ret, (uint64_t bitcode), (bitcode),                               \
      take_bitcode((sm50_bitcode_t)params->handle))                                                                    \
  G(MTLDevice_newSharedBufferWithBytes, obj_handle_t, obj_constptr_uint64_obj_ret,                                     \
      (obj_handle_t device, const void *bytes, uint64_t length), (device, {bytes}, length),                            \
      [(id<MTLDevice>)params->handle newBufferWithBytes:params->bytes.ptr                                              \
                                                  length:params->length                                                \
                                                 options:MTLResourceStorageModeShared])                                \
  D(WMTWaitForCPUValue, obj_uint64_noret, (const void *address, uint64_t value), (PtrToUInt64(address), value),         \
      wait_for_cpu_value((void *)params->handle, params->arg))                                                         \
  D(WMTWakeCPUWaiters, obj_noret, (const void *address), (PtrToUInt64(address)),                                        \
      wake_cpu_waiters((void *)params->handle))                                                                        \
  X(WMTGetScreenTiming)                                                                                               \
  D(CacheWriter_indexArchive, index_archive,                                                                           \
      (obj_handle_t writer, const void *keys, uint64_t stride, uint64_t count, uint64_t file),                         \
      (writer, {keys}, stride, count, file),                                                                           \
      cache_index_archive(params))                                                                                    \
  G(MTLResource_allocatedSize, uint64_t, obj_uint64_ret, (obj_handle_t resource), (resource),                          \
      [(id<MTLResource>)params->handle allocatedSize])                                                                \
  D(MTLCommandBuffer_commitSignaling, obj_obj_uint64_noret,                                                            \
      (obj_handle_t cmdbuf, obj_handle_t event, uint64_t value), (cmdbuf, event, value),                               \
      commit_signaling(params))                                                                                       \
  WMT_RENDER_PASS(D, MTL4CommandBuffer_encodeRenderPass, metal4_render_pass)                                           \
  D(MTL4CommandQueue_agePools, obj_uint64_noret, (obj_handle_t queue, bool drain), (queue, drain),                    \
      metal4_age_pools((id)params->handle, params->arg))                                                    \
  G(WMTDiagNow, uint64_t, uint64_ret, (void), (), clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW))                          \
  X(CacheWriter_finish)                                                                                                \
  D(MTLCommandBuffer_useResidencySet, obj_obj_noret, (obj_handle_t cmdbuf, obj_handle_t set), (cmdbuf, set),           \
      [(id<MTLCommandBuffer>)params->handle useResidencySet:(id<MTLResidencySet>)params->arg])                        \
  D(MTLCommandQueue_removeResidencySet, obj_obj_noret, (obj_handle_t queue, obj_handle_t set), (queue, set),           \
      [(id<MTLCommandQueue>)params->handle removeResidencySet:(id<MTLResidencySet>)params->arg])                       \
  D(MTLCommandBuffer_commitAndSignal, obj_obj_uint64_noret,                                                            \
      (obj_handle_t cmdbuf, obj_handle_t event, uint64_t value), (cmdbuf, event, value), {                             \
        id<MTLCommandBuffer> commands = (id<MTLCommandBuffer>)params->handle;                                          \
        [commands encodeSignalEvent:(id<MTLSharedEvent>)params->arg0 value:params->arg1];                              \
        [commands commit];                                                                                             \
      })                                                                                                               \
  D(MTL4CommandBuffer_commitAndSignal, obj_noret, (obj_handle_t buffer), (buffer),                                     \
      metal4_commit_and_signal(params->handle))                                                                        \
  G(MTL4CommandBuffer_commitSegment, struct WMTMetal4Segment, obj_segment_ret, (obj_handle_t buffer), (buffer),       \
      metal4_commit_segment(params->handle))                                                                           \
  X(MTLCommandBuffer_encodeComputePass)                                                                                \
  WMT_RENDER_PASS(D, MTLCommandBuffer_encodeRenderPass, metal_render_pass)

#define WMT_UNPAREN(...) __VA_ARGS__
#define WMT_UNIX_CALL_CODE(name, ...) WMTUnix_##name,
enum WMTUnixCall {
  WMT_UNIX_CALLS(WMT_UNIX_CALL_CODE, WMT_UNIX_CALL_CODE, WMT_UNIX_CALL_CODE, WMT_UNIX_CALL_CODE) WMTUnixCallCount
};
#undef WMT_UNIX_CALL_CODE

#endif
