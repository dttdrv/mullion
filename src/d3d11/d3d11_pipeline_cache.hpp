#pragma once
#include "d3d11_input_layout.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_state_object.hpp"
#include "sha1/sha1_util.hpp"

namespace mullion {

class MTLD3D11PipelineCacheBase {
public:
  virtual ~MTLD3D11PipelineCacheBase() {}
  virtual HRESULT AddVertexShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11VertexShader **ppShader) = 0;
  virtual HRESULT AddPixelShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11PixelShader **ppShader) = 0;
  virtual HRESULT AddHullShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11HullShader **ppShader) = 0;
  virtual HRESULT AddDomainShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11DomainShader **ppShader) = 0;
  virtual HRESULT
  AddGeometryShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11GeometryShader **ppShader) = 0;
  virtual HRESULT AddComputeShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11ComputeShader **ppShader) = 0;
  virtual HRESULT AddInputLayout(
      const void *pShaderBytecodeWithInputSignature, const D3D11_INPUT_ELEMENT_DESC *pInputElementDesc,
      UINT NumElements, IMTLD3D11InputLayout **ppInputLayout
  ) = 0;
  virtual HRESULT AddStreamOutputLayout(
      const void *pShaderBytecode, UINT BytecodeLength, UINT NumEntries, const D3D11_SO_DECLARATION_ENTRY *pEntries, UINT NumStrides,
      const UINT *pStrides, UINT RasterizedStream, IMTLD3D11StreamOutputLayout **ppSOLayout
  ) = 0;
  virtual HRESULT AddBlendState(const D3D11_BLEND_DESC1 *pBlendDesc, IMTLD3D11BlendState **ppBlendState) = 0;
  virtual MTLCompiledGraphicsPipeline *GraphicsPipeline(const MTL_GRAPHICS_PIPELINE_DESC &desc) = 0;
  virtual MTLCompiledComputePipeline *ComputePipeline(ManagedShader shader) = 0;
  virtual WMT::Reference<WMT::RenderPipelineState> NewRenderPipelineState(
      const WMTRenderPipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) = 0;
  virtual WMT::Reference<WMT::RenderPipelineState> NewMeshRenderPipelineState(
      const WMTMeshRenderPipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) = 0;
  virtual WMT::Reference<WMT::ComputePipelineState> NewComputePipelineState(
      const WMTComputePipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) = 0;
};

std::unique_ptr<MTLD3D11PipelineCacheBase>
InitializePipelineCache(MTLD3D11Device *device);

} // namespace mullion
