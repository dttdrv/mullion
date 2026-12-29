#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "../../src/winemetal/unix/render_pass_descriptor.h"
#include <chrono>
#include <cstdio>
#include <cstring>

#define CHECK(x)                                                                                                       \
  if (!(x))                                                                                                            \
    return std::printf("failed: %s\n", #x), 1

static MTLRenderPassDescriptor *
build_legacy(const WMTRenderPassInfo *info) {
  MTLRenderPassDescriptor *descriptor = [[MTLRenderPassDescriptor alloc] init];
  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].clearColor = MTLClearColorMake(
        info->colors[i].clear_color.r, info->colors[i].clear_color.g, info->colors[i].clear_color.b,
        info->colors[i].clear_color.a
    );
    descriptor.colorAttachments[i].level = info->colors[i].level;
    descriptor.colorAttachments[i].slice = info->colors[i].slice;
    descriptor.colorAttachments[i].depthPlane = info->colors[i].depth_plane;
    descriptor.colorAttachments[i].texture = (id<MTLTexture>)info->colors[i].texture;
    descriptor.colorAttachments[i].loadAction = (MTLLoadAction)info->colors[i].load_action;
    descriptor.colorAttachments[i].storeAction = (MTLStoreAction)info->colors[i].store_action;
    descriptor.colorAttachments[i].resolveTexture = (id<MTLTexture>)info->colors[i].resolve_texture;
    descriptor.colorAttachments[i].resolveLevel = info->colors[i].resolve_level;
    descriptor.colorAttachments[i].resolveSlice = info->colors[i].resolve_slice;
    descriptor.colorAttachments[i].resolveDepthPlane = info->colors[i].resolve_depth_plane;
  }
  return [descriptor autorelease];
}

int
main(int argc, char **argv) {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLTexture> rt0 = nil;
    id<MTLTexture> rt3 = nil;
    id<MTLTexture> msaa = nil;

    if (device) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:32
                                                                                   height:32
                                                                                mipmapped:YES];
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      td.storageMode = MTLStorageModePrivate;
      rt0 = [[device newTextureWithDescriptor:td] autorelease];
      rt3 = [[device newTextureWithDescriptor:td] autorelease];

      MTLTextureDescriptor *msaaTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                        width:32
                                                                                       height:32
                                                                                    mipmapped:NO];
      msaaTd.textureType = MTLTextureType2DMultisample;
      msaaTd.sampleCount = 4;
      msaaTd.usage = MTLTextureUsageRenderTarget;
      msaaTd.storageMode = MTLStorageModePrivate;
      msaa = [[device newTextureWithDescriptor:msaaTd] autorelease];
    } else {
      // Headless CI runner without a Metal device: validate descriptor population with stub objects.
      rt0 = (id<MTLTexture>)[[[NSObject alloc] init] autorelease];
      rt3 = (id<MTLTexture>)[[[NSObject alloc] init] autorelease];
      msaa = (id<MTLTexture>)[[[NSObject alloc] init] autorelease];
    }

    // 1. Sparse MRT (slots 0 + 3) + clear/load actions; unused slots remain nil.
    WMTRenderPassInfo info{};
    info.colors[0].texture = (obj_handle_t)rt0;
    info.colors[0].level = 1;
    info.colors[0].slice = 0;
    info.colors[0].load_action = WMTLoadActionClear;
    info.colors[0].store_action = WMTStoreActionStore;
    info.colors[0].clear_color = {0.25, 0.5, 0.75, 1.0};

    info.colors[3].texture = (obj_handle_t)rt3;
    info.colors[3].load_action = WMTLoadActionLoad;
    info.colors[3].store_action = WMTStoreActionStore;
    info.colors[3].clear_color = {0.9, 0.8, 0.7, 0.6};

    MTLRenderPassDescriptor *fast = [[[MTLRenderPassDescriptor alloc] init] autorelease];
    wmt_set_attachments(fast, &info, {});

    CHECK(fast.colorAttachments[0].texture == rt0);
    CHECK(fast.colorAttachments[0].level == 1);
    CHECK(fast.colorAttachments[0].loadAction == MTLLoadActionClear);
    CHECK(fast.colorAttachments[0].storeAction == MTLStoreActionStore);
    CHECK(fast.colorAttachments[0].clearColor.red == 0.25);
    CHECK(fast.colorAttachments[0].clearColor.green == 0.5);
    CHECK(fast.colorAttachments[0].clearColor.blue == 0.75);
    CHECK(fast.colorAttachments[0].clearColor.alpha == 1.0);
    CHECK(fast.colorAttachments[1].texture == nil);
    CHECK(fast.colorAttachments[2].texture == nil);
    CHECK(fast.colorAttachments[3].texture == rt3);
    CHECK(fast.colorAttachments[3].loadAction == MTLLoadActionLoad);
    CHECK(fast.colorAttachments[3].storeAction == MTLStoreActionStore);
    // clearColor is skipped when load_action != WMTLoadActionClear, keeping Metal's default.
    CHECK(fast.colorAttachments[3].clearColor.red == 0.0);
    CHECK(fast.colorAttachments[7].texture == nil);

    // 2. MSAA resolve attachment.
    WMTRenderPassInfo msaaInfo{};
    msaaInfo.colors[0].texture = (obj_handle_t)msaa;
    msaaInfo.colors[0].load_action = WMTLoadActionClear;
    msaaInfo.colors[0].store_action = WMTStoreActionMultisampleResolve;
    msaaInfo.colors[0].resolve_texture = (obj_handle_t)rt0;
    msaaInfo.colors[0].resolve_level = 0;

    MTLRenderPassDescriptor *msaaPass = [[[MTLRenderPassDescriptor alloc] init] autorelease];
    wmt_set_attachments(msaaPass, &msaaInfo, {});
    CHECK(msaaPass.colorAttachments[0].texture == msaa);
    CHECK(msaaPass.colorAttachments[0].resolveTexture == rt0);
    CHECK(msaaPass.colorAttachments[0].resolveLevel == 0);
    CHECK(msaaPass.colorAttachments[0].storeAction == MTLStoreActionMultisampleResolve);

    // the same color slot goes from resolved to ordinary, then disappears
    auto reuse = [&](auto *descriptor) {
      auto live = wmt_set_attachments(descriptor, &msaaInfo, {});
      CHECK(descriptor.colorAttachments[0].resolveTexture == rt0);
      live = wmt_set_attachments(descriptor, &info, live);
      CHECK(descriptor.colorAttachments[0].texture == rt0);
      CHECK(descriptor.colorAttachments[0].resolveTexture == nil);
      CHECK(descriptor.colorAttachments[3].texture == rt3);
      live = wmt_set_attachments(descriptor, &msaaInfo, live);
      CHECK(descriptor.colorAttachments[3].texture == nil);
      WMTRenderPassInfo empty{};
      wmt_set_attachments(descriptor, &empty, live);
      CHECK(descriptor.colorAttachments[0].texture == nil);
      CHECK(descriptor.colorAttachments[0].resolveTexture == nil);
      return 0;
    };
    CHECK(!reuse([MTLRenderPassDescriptor renderPassDescriptor]));
    if (@available(macOS 26.0, *))
      CHECK(!reuse([[[MTL4RenderPassDescriptor alloc] init] autorelease]));

    // 3. When a GPU is present, verify Metal accepts both descriptors for real encoder creation.
    if (device) {
      id<MTLCommandQueue> queue = [[device newCommandQueue] autorelease];
      id<MTLCommandBuffer> cmd = [queue commandBuffer];
      id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:fast];
      CHECK(enc != nil);
      [enc endEncoding];

      id<MTLRenderCommandEncoder> msaaEnc = [cmd renderCommandEncoderWithDescriptor:msaaPass];
      CHECK(msaaEnc != nil);
      [msaaEnc endEncoding];
      [cmd commit];
      [cmd waitUntilCompleted];
      [device release];
    }

    // 4. Optional micro-benchmark (--bench) comparing legacy 8-slot vs fast 1-slot path.
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
      WMTRenderPassInfo single{};
      single.colors[0].texture = (obj_handle_t)rt0;
      single.colors[0].load_action = WMTLoadActionLoad;
      single.colors[0].store_action = WMTStoreActionStore;
      constexpr int N = 20000;
      auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < N; i++) {
        @autoreleasepool {
          (void)build_legacy(&single);
        }
      }
      auto t1 = std::chrono::steady_clock::now();
      for (int i = 0; i < N; i++) {
        @autoreleasepool {
          MTLRenderPassDescriptor *d = [[MTLRenderPassDescriptor alloc] init];
          wmt_set_attachments(d, &single, {});
          [d release];
        }
      }
      auto t2 = std::chrono::steady_clock::now();
      double legacy_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      double fast_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
      std::printf("legacy=%.2f ms  fast=%.2f ms  speedup=%.2fx\n", legacy_ms, fast_ms, legacy_ms / fast_ms);
    }

    std::puts("passed");
  }
  return 0;
}
