#pragma once

#include "d3d11_context_interface.hpp"
#include "com/com_pointer.hpp"
#include "d3d11_3.h"
#include "d3d11_multithread.hpp"
#include "dxgi_interfaces.h"
#include "mullion_device.hpp"
#include "mullion_format.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_memory.hpp"
#include "mullion_texture_pool.hpp"
#include "sha1/sha1_util.hpp"
#include "thread.hpp"
#include <algorithm>
#include <atomic>
#include <utility>
#include <vector>

struct MTL_GRAPHICS_PIPELINE_DESC;
struct IMTLD3D11RasterizerState;

namespace mullion {

class MTLCompiledGraphicsPipeline;
class MTLCompiledComputePipeline;
class Shader;

class MTLD3D11Device : public ID3D11Device5 {
public:
  struct VertexInputLimits {
    UINT slots, elements;

    UINT
    BoundCount(UINT first, UINT count) const {
      return first < slots ? std::min(count, slots - first) : 0;
    }
  };

  explicit MTLD3D11Device(VertexInputLimits limits) : vertex_inputs(limits) {}
  const VertexInputLimits vertex_inputs;

  virtual WMT::Device STDMETHODCALLTYPE GetMTLDevice() = 0;

  virtual MTLCompiledGraphicsPipeline *GraphicsPipeline(const MTL_GRAPHICS_PIPELINE_DESC &desc) = 0;
  virtual MTLCompiledComputePipeline *ComputePipeline(Shader *shader) = 0;

  virtual WMT::Reference<WMT::RenderPipelineState> NewRenderPipelineState(
      const WMTRenderPipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) = 0;

  virtual WMT::Reference<WMT::RenderPipelineState> NewMeshRenderPipelineState(
      const WMTMeshRenderPipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) = 0;

  virtual WMT::Reference<WMT::ComputePipelineState> NewComputePipelineState(
      const WMTComputePipelineInfo &info, const Sha1Digest &archive_key, WMT::Reference<WMT::Error> &error
  ) = 0;

  virtual bool IsTraced() = 0;

  virtual IMTLD3D11RasterizerState *GetDefaultRasterizerState() = 0;

  virtual Device& GetMullionDevice() = 0;

  virtual void CreateCommandList(ID3D11CommandList** pCommandList) = 0;

  FormatCapabilities format_caps;

  virtual IMTLD3D11DeviceContext *GetImmediateContextPrivate() = 0;

  virtual unsigned int GetDirectXVersion() = 0;

  d3d11_device_mutex mutex;
  bool shares_with_d3d12 = false;
  // the device has made a resource whose uses by draws and dispatches are recorded (WrappedResourceState)
  std::atomic<bool> records_uses = false;

  // a view of `texture` in `format` that casts it without Metal's format view (Texture::deferFormatView) makes the
  // allocation with it the immediate context moves the texture to at its next operation, before the view's first use
  // (TakeFormatViewMoves). false where the allocation cannot be made
  bool PrepareFormatView(Texture *texture, WMTPixelFormat format);
  bool FormatViewMovesPending() const { return format_view_pending_.load(std::memory_order_acquire); }
  std::vector<std::pair<Rc<Texture>, Rc<TextureAllocation>>> TakeFormatViewMoves();

  // released render targets, closed with the device. such a texture is zeroed when made all the same
  // (ResourceInitializer::initWithZero), as a new one is
  std::shared_ptr<TexturePool> texture_pool;
  struct TexturePoolClose {
    MTLD3D11Device *device;
    ~TexturePoolClose() {
      if (device->texture_pool)
        device->texture_pool->close();
    }
  } texture_pool_close{this};

private:
  mullion::mutex format_view_mutex_;
  std::vector<std::pair<Rc<Texture>, Rc<TextureAllocation>>> format_view_moves_; // under format_view_mutex_
  std::atomic<bool> format_view_pending_ = false;
};

D3D_FEATURE_LEVEL GetMaxFeatureLevel(WMT::Device device);

Com<IMTLDXGIDevice> CreateD3D11Device(std::unique_ptr<Device> &&device,
                                      IMTLDXGIAdapter *pAdapter,
                                      D3D_FEATURE_LEVEL FeatureLevel,
                                      UINT Flags);
} // namespace mullion
