#pragma once
#include "com/com_guid.hpp"
#include "d3d11.h"

struct MTL_TEMPORAL_UPSCALE_D3D11_DESC {
  UINT InputContentWidth; // can be 0, which means full width
  UINT InputContentHeight; // can be 0, which means full height
  BOOL AutoExposure;
  BOOL InReset;
  BOOL DepthReversed;
  BOOL MotionVectorInDisplayRes;
  ID3D11Resource *Color;
  ID3D11Resource *Depth;
  ID3D11Resource *MotionVector;
  ID3D11Resource *Output;
  FLOAT MotionVectorScaleX;
  FLOAT MotionVectorScaleY;
  FLOAT PreExposure;
  ID3D11Resource *ExposureTexture;
  FLOAT JitterOffsetX;
  FLOAT JitterOffsetY;
  // the motion vectors were made with the jittered projections (NVSDK_NGX_DLSS_Feature_Flags_MVJittered)
  BOOL MotionVectorJittered;
};

DEFINE_COM_INTERFACE("43ace3ce-1956-448b-a4eb-aee68bdeb283",
                     IMTLD3D11ContextExt)
    : public IUnknown{
   virtual void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D11_DESC *pDesc) = 0;
   virtual void STDMETHODCALLTYPE BeginUAVOverlap() = 0;
   virtual void STDMETHODCALLTYPE EndUAVOverlap() = 0;
};

typedef enum MTL_FEATURE {
  MTL_FEATURE_METALFX_TEMPORAL_SCALER = 0,
  // MTL_FEATURE_METALFX_TEMPORAL_SCALES_DATA
  MTL_FEATURE_METALFX_TEMPORAL_SCALES = 1,
} MTL_FEATURE;

// the ratios of the output's size to the input content's that MetalFX's temporal scaler takes on the device
// (MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:, ...MaxScaleForDevice:)
typedef struct MTL_FEATURE_METALFX_TEMPORAL_SCALES_DATA {
  FLOAT MinScale;
  FLOAT MaxScale;
} MTL_FEATURE_METALFX_TEMPORAL_SCALES_DATA;

DEFINE_COM_INTERFACE("19a8e35a-38be-418f-94e3-9f7323936870", IMTLD3D11ContextExt1) : public IMTLD3D11ContextExt {
  virtual HRESULT STDMETHODCALLTYPE CheckFeatureSupport(
      MTL_FEATURE Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize
  ) = 0;
};

enum class StreamAccess { Current, Discard, Preserve };

// only on the D3D9 layer's immediate context. the buffer owns the bytes until its next rename.
DEFINE_COM_INTERFACE("83f706a3-320b-4947-a26d-637fa5b647a3", IMTLD3D11ContextExt2) : public IMTLD3D11ContextExt1 {
  virtual char *STDMETHODCALLTYPE AcquireStream(ID3D11Buffer * buffer, StreamAccess access) = 0;
};

DEFINE_COM_INTERFACE("efc77ae6-2179-4c0a-b844-7661ca0dcde7", IMTLD3D11DeviceExt)
    : public IUnknown {
  virtual void STDMETHODCALLTYPE SetShaderExtensionSlot(UINT Slot) = 0;
};
