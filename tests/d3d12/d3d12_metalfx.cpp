// contract: MetalFX upscaling recorded in a command list (IMTLD3D12CommandListExt, what Mullion's NGX bridge records
// DLSS with) runs after the list's earlier work and before its later work, reads the inputs DLSS is given as DLSS
// reads them, and writes an image whose content is its input's. a uniform image is that image at any scale, so the
// output must be the input's color in every texel, within one unit of the 8-bit output. the inputs are cleared by the
// same list right before the upscale, and the output is copied right after it, so a pass out of order reads or leaves
// the bytes of the frame before. depth and exposure are R32_TYPELESS and motion vectors R16G16_TYPELESS, as games
// create them; motion vectors in other formats are read through their format, as DLSS reads its inputs ("DLSS uses
// formatted reads so should handle most input buffer formats", DLSS Programming Guide 3.3): normalized ones with the
// scale that makes them pixels move the image as the same motion in floats does. motion
// vectors at the output resolution (DLSS without NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) are taken too: frames of one
// color, the second not in reset, come out that color with them, and a square that moves between two frames comes out
// the same image whether its motion is given at the input resolution or, as the same motion, at the output's.
// MetalFX reads the motion vectors at the output resolution itself where it does (macOS 27), and Mullion brings them
// to the input's elsewhere and with metalfx.outputResolutionMotionVectors off (`downscaled`): the scaler's log line
// says which. motion vectors that hold the frames' jitter (NVSDK_NGX_DLSS_Feature_Flags_MVJittered) are taken as
// well: frames of one color come out that color with them. the render sizes NGX's optimal settings give are ones
// MetalFX takes: the output's size over each is within the scales MetalFX takes on the device. content that starts
// inside its textures (DLSS's Subrect.Base), one color there and another around it, comes out that one color. a
// reactive mask (DLSS's Bias.Current.Color.Mask) of 1 has a frame not in reset show less of the frame before than it
// does without one. a scaler made ready (`warm`) whose first frame the game marks a reset is reset once:
// the frame after, not in reset, shows that first frame.
// content that comes in the corner of larger textures than in the frame before (Unreal's pooled scene
// textures, metalsharp/MetalSharp-Wine#209) is the same frame: its image has the history of the frames before, as it
// has in textures that stay, and nothing of the textures' rest, with the spatial scaler and the interpolator too
#include "d3d12_test.hpp"
#include "../../src/d3d12/d3d12_interfaces.hpp"
#include "../../src/nvngx/nvngx.hpp"
#include "../../src/winemetal/winemetal.h"
#include <array>
#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <vector>

struct Texture {
  ComPtr<ID3D12Resource> resource;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
};

// a square of `side` input pixels at x, y, with the motion vector `motion` at each of its input pixels and `given` at
// each of its output pixels; no motion around it
struct Moved {
  LONG x, y, side;
  float motion[4], given[4];
};

using init_t = NVNGX_RESULT (*)(unsigned long long, const wchar_t *, ID3D12Device *, const void *, unsigned int);
using parameters_t = NVNGX_RESULT (*)(NVNGXParameter **);
using destroy_t = NVNGX_RESULT (*)(NVNGXParameter *);
using create_t = NVNGX_RESULT (*)(ID3D12GraphicsCommandList *, unsigned int, NVNGXParameter *, unsigned int **);
using evaluate_t = NVNGX_RESULT (*)(ID3D12GraphicsCommandList *, const unsigned int *, NVNGXParameter *, void *);
using release_t = NVNGX_RESULT (*)(unsigned int *);
using shutdown_t = NVNGX_RESULT (*)(ID3D12Device *);

// the lines of the D3D12 log in `directory` that hold `text`
static UINT
logged(const char *directory, const char *text) {
  WIN32_FIND_DATAA found;
  auto search = FindFirstFileA((std::string(directory) + "\\*_d3d12.log").c_str(), &found);
  if (search == INVALID_HANDLE_VALUE)
    return 0;
  FindClose(search);
  UINT count = 0;
  std::ifstream log(std::string(directory) + "\\" + found.cFileName);
  for (std::string line; std::getline(log, line);)
    count += line.find(text) != std::string::npos;
  return count;
}

int
main(int argc, char **argv) {
  bool ngx = false, downscaled = false, warm = false;
  for (int i = 1; i < argc; i++) {
    ngx |= !strcmp(argv[i], "ngx");
    downscaled |= !strcmp(argv[i], "downscaled");
    warm |= !strcmp(argv[i], "warm");
  }
  // a temporal scaler is made ready on a thread of its own, and frames are upscaled spatially until it is
  // (src/d3d12/d3d12_command_list.cpp, TemporalUpscale): `warm` tests that, and the rest tests the images a temporal
  // scaler makes from its first frame, with scalers made where they are asked for
  if (!warm)
    SetEnvironmentVariableA("MULLION_METALFX_WARM", "0");
  // the log says how each scaler reads motion vectors at the output resolution; `downscaled` has Mullion bring them to
  // the input's where MetalFX would read them at the output's
  char temporary[MAX_PATH], directory[MAX_PATH];
  CHECK(GetTempPathA(sizeof(temporary), temporary) && GetTempFileNameA(temporary, "mfx", 0, directory) ? S_OK : E_FAIL);
  DeleteFileA(directory);
  CHECK(CreateDirectoryA(directory, nullptr) ? S_OK : E_FAIL);
  SetEnvironmentVariableA("MULLION_LOG_PATH", directory);
  if (downscaled) {
    char config[4096] = "";
    GetEnvironmentVariableA("MULLION_CONFIG", config, sizeof(config));
    SetEnvironmentVariableA(
        "MULLION_CONFIG",
        (std::string(config) + (*config ? ";" : "") + "metalfx.outputResolutionMotionVectors=False").c_str()
    );
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  ComPtr<IMTLD3D12CommandListExt> ext;
  step("the list's MetalFX extension");
  CHECK(list.As(&ext));
  if (!ext->SupportsTemporalUpscale()) {
    printf("skipped: no MetalFX temporal scaler on this device\n");
    return 77;
  }

  const UINT width = 256, height = 144, scale = 2, out_width = width * scale, out_height = height * scale;
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  const UINT rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  UINT rtv_count = 0;
  // a texture in `state`, with a render target view of `view` where it is cleared before each upscale
  auto texture = [&](DXGI_FORMAT format, DXGI_FORMAT view, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags,
                     D3D12_RESOURCE_STATES state) {
    Texture t;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, format, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&t.resource));
    if (t.resource && view != DXGI_FORMAT_UNKNOWN) {
      t.rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
      t.rtv.ptr += rtv_count++ * rtv_size;
      D3D12_RENDER_TARGET_VIEW_DESC rtv{view, D3D12_RTV_DIMENSION_TEXTURE2D};
      device->CreateRenderTargetView(t.resource.Get(), &rtv, t.rtv);
    }
    return t;
  };
  const auto input = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  // the inputs a pool gives in larger textures, whose corner the frame fills
  const UINT pooled_side = 320;
  const auto target = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  auto color = texture(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, target, input);
  auto depth = texture(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, width, height, target, input);
  auto motion = texture(DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, width, height, target, input);
  auto display_depth = texture(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, out_width, out_height, target, input);
  auto display_motion =
      texture(DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, out_width, out_height, target, input);
  auto exposure = texture(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, 1, 1, target, input);
  auto normalized = texture(DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SNORM, width, height, target, input);
  auto packed = texture(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, target, input);
  // DLSS's mask of how much each pixel takes of its current color: all of it
  auto mask = texture(DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, width, height, target, input);
  auto pooled_color =
      texture(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, pooled_side, pooled_side, target, input);
  auto pooled_depth = texture(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, pooled_side, pooled_side, target, input);
  auto pooled_motion =
      texture(DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, pooled_side, pooled_side, target, input);
  // what a frame interpolator reads besides: the presented frame
  auto presented = texture(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, out_width, out_height, target, input);
  auto output = texture(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, out_width, out_height,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  CHECK(color.resource && depth.resource && motion.resource && exposure.resource && normalized.resource &&
                packed.resource && output.resource && display_motion.resource && mask.resource &&
                display_depth.resource && pooled_color.resource && pooled_depth.resource && pooled_motion.resource &&
                presented.resource
            ? S_OK
            : E_FAIL);
  CHECK(list->Reset(allocator.Get(), nullptr));
  MTL_TEMPORAL_UPSCALE_D3D12_DESC valid{};
  valid.Color = color.resource.Get();
  valid.Output = output.resource.Get();
  valid.Depth = depth.resource.Get();
  valid.MotionVector = motion.resource.Get();
  valid.ExposureTexture = exposure.resource.Get();
  valid.PreExposure = valid.MotionVectorScaleX = valid.MotionVectorScaleY = 1;
  // a missing input is refused; inputs DLSS would not be given are upscaled anyway, as a game's ray traced frame
  // gives them (src/d3d12/d3d12_command_list.cpp, TemporalUpscale), so only the missing ones are tried here
  auto refused = [&](auto change, const char *name) {
    auto invalid = valid;
    change(invalid);
    IMTLD3D12Upscaler *cache = nullptr;
    expect(ext->TemporalUpscale(&invalid, &cache) == E_INVALIDARG, "%s was accepted", name);
    expect(!cache, "%s created a scaler", name);
    if (cache)
      cache->Destroy();
  };
  step("missing temporal MetalFX inputs");
  refused([](auto &d) { d.Depth = nullptr; }, "no depth");
  refused([](auto &d) { d.MotionVector = nullptr; }, "no motion vectors");
  refused([](auto &d) { d.Output = nullptr; }, "no output");

  CHECK(list->Close());
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 bytes;
  auto out_desc = output.resource->GetDesc();
  device->GetCopyableFootprints(&out_desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
  auto read_back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  // the input-resolution motion vectors the upscale is given, and the scale that makes their values pixels
  Texture *given = &motion;
  float given_scale[2] = {1, 1};
  // the reactive mask the upscale is given, if any
  Texture *reactive = nullptr;

  // the color, depth and motion vectors are the pool's larger ones from here, or the frame's own again
  auto swap_pool = [&] {
    std::swap(color, pooled_color);
    std::swap(depth, pooled_depth);
    std::swap(motion, pooled_motion);
  };
  // the size of the frame's content is given, as DLSS's Render.Subrect.Dimensions
  bool sized = false;

  // one frame upscaled by what `record` records into the list: the color is `a` in the squares of a checkerboard of
  // `square` texels and `b` between them (one color when `square` is 0), or in the one square of `moved`; the
  // output's texels, tightly
  auto upscaled = [&](const BYTE *a, const BYTE *b, UINT square, const std::function<bool()> &record,
                      const Moved *moved = nullptr, const D3D12_RECT *content = nullptr) {
    std::vector<BYTE> texels;
    if (FAILED(forget(read_back.Get())) || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))
      return texels;
    auto rgba = [](const BYTE *c) { return std::array<float, 4>{c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3] / 255.0f}; };
    const auto fa = rgba(a), fb = rgba(b);
    std::vector<D3D12_RECT> squares;
    for (UINT y = 0; square && y < height; y += square)
      for (UINT x = (y / square % 2) * square; x < width; x += 2 * square)
        squares.push_back({LONG(x), LONG(y), LONG(x + square), LONG(y + square)});
    // the output-resolution motion vectors: some pixels' worth of motion, which a uniform image does not show
    const float half[] = {0.5f, 0, 0, 0}, zero[] = {0, 0, 0, 0}, one[] = {1, 0, 0, 0}, some[] = {6, -4, 0, 0};
    // each texture's value, and its value in `rects` where it has any
    struct Clear {
      Texture *texture;
      const float *value, *inside;
      std::vector<D3D12_RECT> rects;
    };
    Clear clears[] = {{&color, fb.data(), fa.data(), squares}, {&depth, half}, {given, zero}, {&exposure, one},
                      {&display_motion, some}, {&mask, one}, {&display_depth, half}};
    if (content)
      clears[0].rects = {*content};
    if (moved) {
      const D3D12_RECT at{moved->x, moved->y, moved->x + moved->side, moved->y + moved->side};
      const LONG times = scale;
      clears[0].rects = {at};
      clears[2] = {given, zero, moved->motion, {at}};
      clears[4] = {&display_motion, zero, moved->given,
                   {{at.left * times, at.top * times, at.right * times, at.bottom * times}}};
    }
    for (auto &[t, value, inside, rects] : clears) {
      transition(list.Get(), t->resource.Get(), input, D3D12_RESOURCE_STATE_RENDER_TARGET);
      list->ClearRenderTargetView(t->rtv, value, 0, nullptr);
      if (!rects.empty())
        list->ClearRenderTargetView(t->rtv, inside, rects.size(), rects.data());
      transition(list.Get(), t->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, input);
    }
    if (!expect(record(), "the upscale was refused")) {
      list->Close();
      return texels;
    }
    transition(list.Get(), output.resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{read_back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src{output.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), output.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
    const BYTE *read;
    if (!expect(ran == S_OK, "the device did not live through it: %08lx", ran) ||
        FAILED(read_back->Map(0, nullptr, (void **)&read)))
      return texels;
    for (UINT y = 0; y < out_height; y++)
      texels.insert(texels.end(), read + footprint.Footprint.RowPitch * y, read + footprint.Footprint.RowPitch * y + out_width * 4);
    read_back->Unmap(0, nullptr);
    return texels;
  };
  // through the extension, as the NGX bridge records it
  auto frame = [&](const BYTE *a, const BYTE *b, UINT square, BOOL reset, IMTLD3D12Upscaler *&scaler,
                   bool at_output = false, const Moved *moved = nullptr, const float *jitter = nullptr) {
    auto record = [&] {
      MTL_TEMPORAL_UPSCALE_D3D12_DESC desc{};
      if (jitter) {
        desc.MotionVectorJittered = TRUE;
        desc.JitterOffsetX = jitter[0];
        desc.JitterOffsetY = jitter[1];
      }
      desc.InReset = reset;
      desc.Color = color.resource.Get();
      desc.Depth = depth.resource.Get();
      desc.MotionVector = (at_output ? &display_motion : given)->resource.Get();
      desc.MotionVectorInDisplayRes = at_output;
      desc.ExposureTexture = exposure.resource.Get();
      desc.Output = output.resource.Get();
      desc.MotionVectorScaleX = at_output ? 1 : given_scale[0];
      desc.MotionVectorScaleY = at_output ? 1 : given_scale[1];
      desc.PreExposure = 1;
      desc.ReactiveMask = reactive ? reactive->resource.Get() : nullptr;
      if (sized) {
        desc.InputContentWidth = width;
        desc.InputContentHeight = height;
      }
      return SUCCEEDED(ext->TemporalUpscale(&desc, &scaler));
    };
    return upscaled(a, b, square, record, moved);
  };
  // how many color channels of two images are more than one unit apart
  auto apart = [](const std::vector<BYTE> &x, const std::vector<BYTE> &y) {
    UINT count = 0;
    for (size_t i = 0; i < x.size() && i < y.size(); i++)
      count += i % 4 != 3 && std::abs(int(x[i]) - int(y[i])) > 1;
    return count;
  };

  // whether an output is `want` in every texel; false when there is none
  auto uniform = [&](const std::vector<BYTE> &read, const BYTE *want) {
    if (!expect(read.size() == out_width * out_height * 4, "no image"))
      return false;
    std::vector<BYTE> image;
    for (UINT i = 0; i < out_width * out_height; i++)
      image.insert(image.end(), want, want + 4);
    UINT off = apart(read, image);
    expect(!off, "%u of %u channels are not the input's color (first texel %u,%u,%u)", off, out_width * out_height * 3,
           read[0], read[1], read[2]);
    return true;
  };

  IMTLD3D12Upscaler *upscaler = nullptr;
  // the colors of two frames, each in reset: the second must be its own, not the first's
  const BYTE frames[][4] = {{64, 128, 192, 255}, {200, 20, 100, 255}};
  // a frame whose content is one color and the rest of its textures another, its content at `x`, `y`
  auto within = [&](UINT x, UINT y, UINT w, UINT h, IMTLD3D12Upscaler *&scaler) {
    const D3D12_RECT at{LONG(x), LONG(y), LONG(x + w), LONG(y + h)};
    auto record = [&] {
      MTL_TEMPORAL_UPSCALE_D3D12_DESC desc{};
      desc.Color = color.resource.Get();
      desc.Depth = depth.resource.Get();
      desc.MotionVector = motion.resource.Get();
      desc.ExposureTexture = exposure.resource.Get();
      desc.Output = output.resource.Get();
      desc.MotionVectorScaleX = desc.MotionVectorScaleY = desc.PreExposure = 1;
      desc.InputContentWidth = w;
      desc.InputContentHeight = h;
      desc.ColorOffsetX = desc.DepthOffsetX = desc.MotionVectorOffsetX = x;
      desc.ColorOffsetY = desc.DepthOffsetY = desc.MotionVectorOffsetY = y;
      return SUCCEEDED(ext->TemporalUpscale(&desc, &scaler));
    };
    return upscaled(frames[0], frames[1], 0, record, nullptr, &at);
  };
  if (warm) {
    // while the scaler is made ready the frame is its content alone too, from the corner and from within, and not the
    // rest of textures a pool made larger; and the pool's other textures do not have another scaler made
    const char *preparing = "MetalFX: making the temporal scaler";
    IMTLD3D12Upscaler *part = nullptr;
    step("a frame in the corner of larger textures, by the spatial scaler");
    swap_pool();
    uniform(within(0, 0, width, height, part), frames[0]);
    expect(!logged(directory, "MetalFX: temporal upscaling"), "the temporal scaler was ready for the first frame");
    swap_pool();
    step("the same frame in textures of its own size");
    uniform(frame(frames[1], frames[1], 0, FALSE, part), frames[1]);
    expect(logged(directory, preparing) == 1, "%u scalers were made ready for one content", logged(directory, preparing));
    if (part)
      part->Destroy();
    part = nullptr;
    step("a frame within its textures, by the spatial scaler");
    uniform(within(48, 24, 192, 108, part), frames[0]);
    if (part)
      part->Destroy();
    const UINT earlier = logged(directory, preparing), took = logged(directory, "MetalFX: temporal upscaling");
    // every frame is upscaled, by the spatial scaler until the temporal one is ready and by that one after: each is
    // the input's color, whichever made it. the log says when the temporal scaler took over
    const char *making = "MetalFX: making the temporal scaler", *taken = "MetalFX: temporal upscaling";
    IMTLD3D12Upscaler *made = nullptr;
    UINT before = 0;
    step("frames of one color until the temporal scaler is ready");
    for (auto start = GetTickCount64(); logged(directory, taken) == took && GetTickCount64() - start < 120000; before++)
      if (!uniform(frame(frames[before % 2], frames[before % 2], 0, FALSE, made), frames[before % 2]))
        return verdict();
    printf("%u frames until the temporal scaler was ready\n", before);
    expect(logged(directory, making) == earlier + 1, "%u scalers were made ready for one set of inputs",
           logged(directory, making) - earlier);
    if (expect(logged(directory, taken) == took + 1, "the temporal scaler was not ready in two minutes")) {
      // its first frame started its history, though not marked a reset: the frames it did not see are not in it.
      // from then on a frame not in reset shows the frame before, which a spatial scaler's would not
      const UINT square = 8;
      step("a checkerboard in reset and not in reset, after its inverse, by the scaler made ready");
      frame(frames[0], frames[1], square, TRUE, made);
      auto reset = frame(frames[1], frames[0], square, TRUE, made);
      frame(frames[0], frames[1], square, FALSE, made);
      auto kept = frame(frames[1], frames[0], square, FALSE, made);
      if (expect(!reset.empty() && !kept.empty(), "no image"))
        expect(apart(reset, kept),
               "a frame not in reset shows nothing of the frame before: the scaler is not temporal");
      expect(logged(directory, making) == earlier + 1 && logged(directory, taken) == took + 1,
             "another scaler was made for the same inputs");
    }
    // other inputs (a reactive mask) have a scaler of their own made ready, and the one of the inputs before is kept:
    // frames of those again are upscaled by it, and no third scaler is made
    reactive = &mask;
    step("frames of other inputs, then of the inputs before");
    expect(uniform(frame(frames[0], frames[0], 0, FALSE, made), frames[0]), "no frame of the other inputs");
    reactive = nullptr;
    expect(uniform(frame(frames[1], frames[1], 0, FALSE, made), frames[1]), "no frame of the inputs before");
    expect(logged(directory, "with the scaler kept for it") == 1, "the scaler of the inputs before was not kept (%u)",
           logged(directory, "with the scaler kept for it"));
    expect(logged(directory, making) == earlier + 2, "%u scalers were made ready for two sets of inputs",
           logged(directory, making) - earlier);
    // one being made ready as its feature is destroyed is waited for
    IMTLD3D12Upscaler *left = nullptr;
    reactive = &mask;
    step("a scaler destroyed while it is made ready");
    expect(!frame(frames[0], frames[0], 0, FALSE, left).empty(), "no image");
    reactive = nullptr;
    // a scaler made ready starts its history with its first frame. when the game marks that frame a reset too, the
    // second frame, not in reset, still shows the first: it is one reset, not two
    IMTLD3D12Upscaler *twice = nullptr;
    step("a scaler made ready whose first frame is in reset, then a frame not in reset");
    {
      const UINT square = 8, ready = logged(directory, taken);
      for (auto start = GetTickCount64(); logged(directory, taken) == ready && GetTickCount64() - start < 120000;)
        if (frame(frames[0], frames[1], square, TRUE, twice).empty())
          break;
      if (expect(logged(directory, taken) == ready + 1, "the scaler was not ready in two minutes")) {
        auto second = frame(frames[1], frames[0], square, FALSE, twice);
        frame(frames[0], frames[1], square, TRUE, twice);
        auto reset = frame(frames[1], frames[0], square, TRUE, twice);
        if (expect(!second.empty() && !reset.empty(), "no image"))
          expect(apart(reset, second),
                 "the frame after the scaler's first, which was in reset, shows nothing of it: it was reset again");
      }
    }
    for (auto scaler : {made, left, twice})
      if (scaler)
        scaler->Destroy();
    return verdict();
  }
  for (auto &want : frames) {
    step("a %ux%u frame of color %u,%u,%u upscaled %ux", width, height, want[0], want[1], want[2], scale);
    if (!uniform(frame(want, want, 0, TRUE, upscaler), want))
      return verdict();
  }

  // a frame in reset shows none of the frames before: it is the image a scaler with no frames before makes of it. a
  // checkerboard and its inverse make the frame before show where a frame is not in reset (the test's own check that
  // it can tell the two apart)
  const UINT square = 8;
  const BYTE *dark = frames[0], *light = frames[1];
  IMTLD3D12Upscaler *fresh = nullptr, *continued = nullptr;
  step("a checkerboard upscaled by a scaler with no frames before");
  auto first = frame(light, dark, square, TRUE, fresh);
  step("the same checkerboard in reset, after its inverse");
  frame(dark, light, square, TRUE, upscaler);
  auto reset = frame(light, dark, square, TRUE, upscaler);
  step("the same checkerboard not in reset, after its inverse");
  frame(dark, light, square, TRUE, continued);
  auto kept = frame(light, dark, square, FALSE, continued);
  if (expect(!first.empty() && !reset.empty() && !kept.empty(), "no image")) {
    expect(!apart(first, reset), "%u channels of the frame in reset show the frame before", apart(first, reset));
    expect(apart(first, kept), "a frame not in reset shows nothing of the frame before: reset cannot be told apart");
  }
  // the same content in the corner of larger textures, then in its own again: the images are those of textures that
  // stay, history and all, made by one scaler
  sized = true;
  std::vector<std::vector<BYTE>> images[2];
  for (bool pool : {false, true}) {
    IMTLD3D12Upscaler *scaler = nullptr;
    step("a checkerboard and its inverse, %s", pool ? "in textures whose size changes" : "in the same textures");
    const UINT made = logged(directory, "MetalFX: temporal upscaling");
    for (UINT i = 0; i < 4; i++) {
      if (pool && i % 2)
        swap_pool();
      images[pool].push_back(frame(i % 2 ? light : dark, i % 2 ? dark : light, square, !i, scaler));
      if (pool && i % 2)
        swap_pool();
    }
    expect(logged(directory, "MetalFX: temporal upscaling") == made + 1, "%u scalers upscaled one content",
           logged(directory, "MetalFX: temporal upscaling") - made);
    if (scaler)
      scaler->Destroy();
  }
  sized = false;
  for (UINT i = 0; i < 4; i++)
    if (expect(!images[0][i].empty() && !images[1][i].empty(), "no image"))
      expect(!apart(images[0][i], images[1][i]), "%u channels of frame %u differ where the textures' size changed",
             apart(images[0][i], images[1][i]), i);
  // and the frames between them: an interpolator that went on has the frame before
  if (ext->SupportsFrameInterpolation()) {
    std::vector<std::vector<BYTE>> between[2];
    const LONG steps = 24;
    for (bool pool : {false, true}) {
      IMTLD3D12Upscaler *interpolator = nullptr;
      step("frames between those of a moving square, %s", pool ? "its depth in textures whose size changes" : "in the same textures");
      for (LONG i = 0; i < 4; i++) {
        const LONG at = 128 + i * steps;
        auto record = [&] {
          const float back[] = {frames[0][0] / 255.0f, frames[0][1] / 255.0f, frames[0][2] / 255.0f, 1},
                      front[] = {frames[1][0] / 255.0f, frames[1][1] / 255.0f, frames[1][2] / 255.0f, 1};
          const D3D12_RECT box{at, 96, at + 64, 160};
          transition(list.Get(), presented.resource.Get(), input, D3D12_RESOURCE_STATE_RENDER_TARGET);
          list->ClearRenderTargetView(presented.rtv, back, 0, nullptr);
          list->ClearRenderTargetView(presented.rtv, front, 1, &box);
          transition(list.Get(), presented.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, input);
          MTL_FRAME_INTERPOLATE_D3D12_DESC desc{};
          desc.InReset = !i;
          desc.Color = presented.resource.Get();
          desc.Depth = depth.resource.Get();
          desc.MotionVector = motion.resource.Get();
          desc.Output = output.resource.Get();
          desc.MotionVectorScaleX = desc.MotionVectorScaleY = 1;
          desc.DeltaTime = 1.0f / 60;
          desc.Near = 0.1f;
          desc.Far = 1000;
          desc.FieldOfView = 60;
          desc.AspectRatio = float(width) / height;
          for (UINT d = 0; d < 4; d++)
            desc.WorldToView[d * 5] = desc.ViewToClip[d * 5] = 1;
          desc.ContentWidth = width;
          desc.ContentHeight = height;
          return SUCCEEDED(ext->FrameInterpolate(&desc, &interpolator));
        };
        const Moved square_at{at / LONG(scale), 48, 32, {-float(steps) / scale}, {}};
        if (pool && i % 2)
          swap_pool();
        between[pool].push_back(upscaled(light, dark, 0, record, &square_at));
        if (pool && i % 2)
          swap_pool();
      }
      if (interpolator)
        interpolator->Destroy();
    }
    for (UINT i = 1; i < 4; i++)
      if (expect(!between[0][i].empty() && !between[1][i].empty(), "no image"))
        expect(!apart(between[0][i], between[1][i]), "%u channels of the frame before frame %u differ",
               apart(between[0][i], between[1][i]), i);
  }
  // a reactive mask of 1 everywhere has each pixel take its current color over its history (DLSS's
  // Bias.Current.Color.Mask, MetalFX's reactiveMaskTexture): a frame not in reset shows less of the frame before
  // with it than without
  IMTLD3D12Upscaler *reacting = nullptr;
  step("the same checkerboard not in reset, after its inverse, with a reactive mask of 1");
  reactive = &mask;
  frame(dark, light, square, TRUE, reacting);
  auto masked = frame(light, dark, square, FALSE, reacting);
  reactive = nullptr;
  if (expect(!first.empty() && !kept.empty() && !masked.empty(), "no image"))
    expect(apart(first, masked) < apart(first, kept),
           "%u channels of the frame with a reactive mask show the frame before, %u without one", apart(first, masked),
           apart(first, kept));
  for (auto scaler : {fresh, continued, upscaler, reacting})
    if (scaler)
      scaler->Destroy();

  IMTLD3D12Upscaler *display = nullptr;
  for (BOOL reset : {TRUE, FALSE}) {
    step("a frame of one color with motion vectors at the output resolution, %s", reset ? "in reset" : "not in reset");
    if (!uniform(frame(frames[0], frames[0], 0, reset, display, true), frames[0]))
      return verdict();
  }
  if (display)
    display->Destroy();

  // motion vectors that hold the frames' jitter (NVSDK_NGX_DLSS_Feature_Flags_MVJittered): nothing moves and the
  // image is one color, so it is that color whatever jitter is taken out of the vectors
  IMTLD3D12Upscaler *jittered = nullptr;
  const float jitters[][2] = {{0.25f, -0.25f}, {-0.375f, 0.125f}};
  for (UINT i = 0; i < 2; i++) {
    step("a frame of one color with jittered motion vectors, %s", i ? "not in reset" : "in reset");
    if (!uniform(frame(frames[0], frames[0], 0, !i, jittered, false, nullptr, jitters[i]), frames[0]))
      return verdict();
  }
  if (jittered)
    jittered->Destroy();

  // a frame whose content starts inside its textures (DLSS's Subrect.Base): the content is one color and the rest of
  // the color texture another, so an upscale that reads the content from the texture's corner shows the other
  const D3D12_RECT content{48, 24, 48 + 192, 24 + 108};
  IMTLD3D12Upscaler *offset = nullptr;
  for (BOOL reset : {TRUE, FALSE}) {
    step("a %ldx%ld frame of one color at %ld,%ld in its textures, %s", content.right - content.left,
         content.bottom - content.top, content.left, content.top, reset ? "in reset" : "not in reset");
    auto record = [&] {
      MTL_TEMPORAL_UPSCALE_D3D12_DESC desc{};
      desc.InReset = reset;
      desc.Color = color.resource.Get();
      desc.Depth = depth.resource.Get();
      desc.MotionVector = motion.resource.Get();
      desc.ExposureTexture = exposure.resource.Get();
      desc.Output = output.resource.Get();
      desc.MotionVectorScaleX = desc.MotionVectorScaleY = desc.PreExposure = 1;
      desc.InputContentWidth = content.right - content.left;
      desc.InputContentHeight = content.bottom - content.top;
      desc.ColorOffsetX = desc.DepthOffsetX = desc.MotionVectorOffsetX = content.left;
      desc.ColorOffsetY = desc.DepthOffsetY = desc.MotionVectorOffsetY = content.top;
      return SUCCEEDED(ext->TemporalUpscale(&desc, &offset));
    };
    if (!uniform(upscaled(frames[0], frames[1], 0, record, nullptr, &content), frames[0]))
      return verdict();
  }
  if (offset)
    offset->Destroy();

  // a light square on dark moves `by` input pixels between a frame in reset and the next. its motion at the output
  // resolution is `scale` times its motion at the input's, in every output pixel of the square: the same motion, so
  // the same image. half that, the numbers of the input's vectors taken as the output's, is another motion: the
  // test's own check that the image shows which motion it was given
  const LONG side = 32, x = 64, y = 56, by = 12;
  const float there = -float(by), there_output = there * scale;
  const Moved start{x, y, side}, moved{x + by, y, side, {there}, {there_output}}, halved{x + by, y, side, {there}, {there}};
  auto moving = [&](bool at_output, const Moved &second) {
    IMTLD3D12Upscaler *scaler = nullptr;
    frame(light, dark, 0, TRUE, scaler, at_output, &start);
    auto image = frame(light, dark, 0, FALSE, scaler, at_output, &second);
    if (scaler)
      scaler->Destroy();
    return image;
  };
  step("a square that moves %ld pixels, its motion given at the input resolution", by);
  auto at_input = moving(false, moved);
  step("the same motion given at the output resolution");
  auto at_output = moving(true, moved);
  step("half that motion given at the output resolution");
  auto other = moving(true, halved);
  if (expect(!at_input.empty() && !at_output.empty() && !other.empty(), "no image")) {
    expect(!apart(at_input, at_output), "%u channels differ between the motion given at the input resolution and at the output's",
           apart(at_input, at_output));
    expect(apart(at_input, other), "half the motion gives the same image: the motion vectors do not show in it");
  }
  // MetalFX read them at the output resolution where it reads them so (macOS 27), and they were brought to the
  // input's elsewhere and when asked to be
  step("who reads motion vectors at the output resolution");
  auto bridge = LoadLibraryA("winemetal.dll");
  auto all_devices = reinterpret_cast<decltype(&WMTCopyAllDevices)>(GetProcAddress(bridge, "WMTCopyAllDevices"));
  auto object = reinterpret_cast<decltype(&NSArray_object)>(GetProcAddress(bridge, "NSArray_object"));
  auto takes = reinterpret_cast<decltype(&MTLDevice_temporalScalerSupport)>(
      GetProcAddress(bridge, "MTLDevice_temporalScalerSupport")
  );
  if (expect(all_devices && object && takes, "Metal bridge unavailable")) {
    WMTFXTemporalScalerSupport support{};
    takes(object(all_devices(), 0), &support);
    bool metalfx = support.output_resolution_motion_vectors && !downscaled;
    UINT read = logged(directory, "motion vectors at the output resolution"),
         brought = logged(directory, "motion vectors brought from the output resolution");
    expect(metalfx ? read && !brought : !read && brought,
           "MetalFX %s them at the output resolution, and %u scalers read them so, %u from the input's",
           metalfx ? "reads" : "does not read", read, brought);
  }

  // the same motion as signed normalized values in units of the input's size, which the scale makes pixels
  step("the same motion given as normalized values");
  given = &normalized;
  given_scale[0] = float(width), given_scale[1] = float(height);
  auto normal = moving(false, {x + by, y, side, {there / width}});
  if (expect(!at_input.empty() && !normal.empty(), "no image"))
    expect(!apart(at_input, normal), "%u channels differ between the motion given as floats and as normalized values",
           apart(at_input, normal));
  // and a frame of one color with motion vectors of four 8-bit normalized channels, as Marvel's Spider-Man 2 gives
  // them (dttdrv/mullion#204)
  step("a frame of one color with motion vectors of four 8-bit normalized channels");
  given = &packed;
  IMTLD3D12Upscaler *bytewise = nullptr;
  uniform(frame(frames[0], frames[0], 0, TRUE, bytewise), frames[0]);
  if (bytewise)
    bytewise->Destroy();
  given = &motion;
  given_scale[0] = given_scale[1] = 1;

  // DLSS through Mullion's NGX core (src/nvngx/nvngx_d3d12.cpp), called as a game's NGX library calls it, where the
  // build has it: resources set as resources or, as Streamline sets them, as plain pointers, and DLSS's defaults for
  // what a game leaves out (no exposure texture; a pre-exposure of 0, or none, for no pre-exposure)
  if (!ngx)
    return verdict();
  step("NGX's core");
  auto core = LoadLibraryA("nvngx.dll");
  if (!expect(core, "nvngx.dll is not there: %lu", GetLastError()))
    return verdict();
  auto init = (init_t)GetProcAddress(core, "NVSDK_NGX_D3D12_Init");
  auto capabilities = (parameters_t)GetProcAddress(core, "NVSDK_NGX_D3D12_GetCapabilityParameters");
  auto allocate = (parameters_t)GetProcAddress(core, "NVSDK_NGX_D3D12_AllocateParameters");
  auto destroy = (destroy_t)GetProcAddress(core, "NVSDK_NGX_D3D12_DestroyParameters");
  auto create = (create_t)GetProcAddress(core, "NVSDK_NGX_D3D12_CreateFeature");
  auto evaluate = (evaluate_t)GetProcAddress(core, "NVSDK_NGX_D3D12_EvaluateFeature");
  auto release = (release_t)GetProcAddress(core, "NVSDK_NGX_D3D12_ReleaseFeature");
  auto shutdown = (shutdown_t)GetProcAddress(core, "NVSDK_NGX_D3D12_Shutdown1");
  if (!expect(init && capabilities && allocate && destroy && create && evaluate && release && shutdown,
              "the core lacks an entry point") ||
      !expect(init(0, L".", device.Get(), nullptr, 0) == NVNGX_RESULT_OK, "NGX did not start"))
    return verdict();
  NVNGXParameter *caps = nullptr, *params = nullptr;
  unsigned int available = 0, *feature = nullptr;
  expect(capabilities(&caps) == NVNGX_RESULT_OK && caps->Get("SuperSampling.Available", &available) == NVNGX_RESULT_OK &&
             available == 1,
         "DLSS is not offered");
  // the render sizes of DLSS's optimal settings, a game's choice of render size, are ones MetalFX's scaler takes: the
  // output's size over each is within the scales MetalFX takes on the device, as are the dynamic range's bounds
  step("DLSS's optimal render sizes for %ux%u", out_width, out_height);
  float min_scale = 0, max_scale = 0;
  ext->GetTemporalUpscaleScales(&min_scale, &max_scale);
  expect(min_scale >= 1 && max_scale >= min_scale, "MetalFX's scales are %g to %g", min_scale, max_scale);
  NVNGX_RESULT (*optimal)(NVNGXParameter *) = nullptr;
  if (caps)
    caps->Get("DLSSOptimalSettingsCallback", (void **)&optimal);
  NVNGXParameter *settings = nullptr;
  if (expect(optimal, "no optimal settings callback") &&
      expect(allocate(&settings) == NVNGX_RESULT_OK, "no parameters")) {
    // a scale of the output's size over a render size, in the device's range
    auto within = [&](UINT output_size, UINT render, const char *what, int mode) {
      float scale = render ? float(output_size) / float(render) : 0;
      expect(render && scale >= min_scale && scale <= max_scale, "mode %d's %s %u is a scale of %g, outside %g to %g",
             mode, what, render, scale, min_scale, max_scale);
    };
    for (int mode = NVNGX_PERFQUALITY_MAXPERF; mode <= NVNGX_PERFQUALITY_DLAA; mode++) {
      settings->Set("Width", out_width);
      settings->Set("Height", out_height);
      settings->Set("PerfQualityValue", mode);
      if (!expect(optimal(settings) == NVNGX_RESULT_OK, "mode %d has no optimal settings", mode))
        continue;
      unsigned sizes[6] = {};
      const char *names[6] = {"OutWidth", "OutHeight", "DLSS.Get.Dynamic.Min.Render.Width",
                              "DLSS.Get.Dynamic.Min.Render.Height", "DLSS.Get.Dynamic.Max.Render.Width",
                              "DLSS.Get.Dynamic.Max.Render.Height"};
      for (int i = 0; i < 6; i++) {
        settings->Get(names[i], &sizes[i]);
        within(i % 2 ? out_height : out_width, sizes[i], names[i], mode);
      }
    }
    destroy(settings);
  }
  if (caps)
    destroy(caps);
  // Ray Reconstruction where MetalFX has its denoiser and the application ships nvngx_dlssd.dll, as NVIDIA's core
  // offers it (HasFeatureLibrary, src/nvngx/nvngx_d3d12.cpp), and nowhere else. the test is the application: an empty
  // file of that name beside it stands for the library, and without one nothing is offered or made
  wchar_t exe[MAX_PATH];
  std::wstring snippet(exe, GetModuleFileNameW(nullptr, exe, MAX_PATH));
  snippet = snippet.substr(0, snippet.find_last_of(L"\\/") + 1) + L"nvngx_dlssd.dll";
  DeleteFileW(snippet.c_str());
  auto denoising_offered = [&] {
    NVNGXParameter *now = nullptr;
    unsigned int denoising = 2;
    if (capabilities(&now) == NVNGX_RESULT_OK && now)
      now->Get("SuperSamplingDenoising.Available", &denoising);
    if (now)
      destroy(now);
    return denoising;
  };
  unsigned int denoising = denoising_offered();
  expect(denoising == 0, "Ray Reconstruction is offered as %u to an application without nvngx_dlssd.dll", denoising);
  bool shipped = false;
  if (HANDLE file = CreateFileW(snippet.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
      expect(file != INVALID_HANDLE_VALUE, "no nvngx_dlssd.dll could be put beside the test: %lu", GetLastError())) {
    CloseHandle(file);
    shipped = true;
  }
  denoising = denoising_offered();
  expect(!shipped || denoising == unsigned(ext->SupportsDenoisedUpscale()),
         "Ray Reconstruction is offered as %u where the denoiser is %s", denoising,
         ext->SupportsDenoisedUpscale() ? "there" : "not");
  step("a DLSS feature for %ux%u to %ux%u", width, height, out_width, out_height);
  if (!expect(allocate(&params) == NVNGX_RESULT_OK, "no parameters"))
    return verdict();
  params->Set("Width", width);
  params->Set("Height", height);
  params->Set("OutWidth", out_width);
  params->Set("OutHeight", out_height);
  params->Set("DLSS.Feature.Create.Flags", int(NVNGX_DLSS_FLAG_MV_LOWRES));
  unsigned sentinel = 0;
  unsigned *handle = &sentinel;
  expect(create(list.Get(), NVNGX_FEATURE_SUPERSAMPLING, nullptr, &handle) == NVNGX_RESULT_INVALID_PARAMETER &&
             !handle, "DLSS creation with no parameters did not reject and clear the handle");
  for (const char *name : {"Width", "Height", "OutWidth", "OutHeight"}) {
    unsigned value = 0;
    params->Get(name, &value);
    params->Set(name, 0u);
    handle = &sentinel;
    auto result = create(list.Get(), NVNGX_FEATURE_SUPERSAMPLING, params, &handle);
    expect(result == NVNGX_RESULT_INVALID_PARAMETER && !handle, "DLSS creation with %s=0 returned %#x, handle %p",
           name, result, (void *)handle);
    if (result == NVNGX_RESULT_OK && handle && handle != &sentinel)
      release(handle);
    params->Set(name, value);
  }
  if (expect(create(list.Get(), NVNGX_FEATURE_SUPERSAMPLING, params, &feature) == NVNGX_RESULT_OK && feature,
             "DLSS was not created")) {
    expect(evaluate(list.Get(), feature, nullptr, nullptr) == NVNGX_RESULT_INVALID_PARAMETER,
           "DLSS ran without parameters");
    params->Set("Color", color.resource.Get());
    params->Set("Output", (void *)output.resource.Get());
    params->Set("Depth", depth.resource.Get());
    params->Set("MotionVectors", (void *)motion.resource.Get());
    params->Set("Reset", 1);
    for (auto &want : frames) {
      step("DLSS of a frame of color %u,%u,%u, pre-exposure %s", want[0], want[1], want[2], &want == frames ? "none" : "0");
      if (&want != frames)
        params->Set("DLSS.Pre.Exposure", 0.0f);
      uniform(upscaled(want, want, 0, [&] { return evaluate(list.Get(), feature, params, nullptr) == NVNGX_RESULT_OK; }),
              want);
    }
    // the frame before shows less in a frame not in reset with DLSS's mask of how much each pixel takes of its
    // current color than without
    auto continued_frame = [&](bool masked) {
      if (masked)
        params->Set("DLSS.Input.Bias.Current.Color.Mask", mask.resource.Get());
      auto run = [&] { return evaluate(list.Get(), feature, params, nullptr) == NVNGX_RESULT_OK; };
      params->Set("Reset", 1);
      upscaled(dark, light, square, run);
      params->Set("Reset", 0);
      auto image = upscaled(light, dark, square, run);
      params->Set("Reset", 1);
      params->Set("DLSS.Input.Bias.Current.Color.Mask", (ID3D12Resource *)nullptr);
      return image;
    };
    step("DLSS of a checkerboard not in reset, after its inverse, without and with a bias mask of 1");
    auto unbiased = continued_frame(false), biased = continued_frame(true);
    if (expect(!first.empty() && !unbiased.empty() && !biased.empty(), "no image"))
      expect(apart(first, biased) < apart(first, unbiased),
             "%u channels of the frame with DLSS's bias mask show the frame before, %u without one",
             apart(first, biased), apart(first, unbiased));
    step("DLSS of a frame whose content starts inside its textures");
    params->Set("DLSS.Render.Subrect.Dimensions.Width", unsigned(content.right - content.left));
    params->Set("DLSS.Render.Subrect.Dimensions.Height", unsigned(content.bottom - content.top));
    for (const char *input : {"Color.Subrect", "Depth.Subrect", "MV.Subrect"}) {
      params->Set(("DLSS.Input." + std::string(input) + ".Base.X").c_str(), unsigned(content.left));
      params->Set(("DLSS.Input." + std::string(input) + ".Base.Y").c_str(), unsigned(content.top));
    }
    auto run = [&] { return evaluate(list.Get(), feature, params, nullptr) == NVNGX_RESULT_OK; };
    uniform(upscaled(frames[0], frames[1], 0, run, nullptr, &content), frames[0]);
    params->Set("DLSS.Render.Subrect.Dimensions.Width", 0u);
    params->Set("DLSS.Render.Subrect.Dimensions.Height", 0u);
    for (const char *input : {"Color.Subrect", "Depth.Subrect", "MV.Subrect"}) {
      params->Set(("DLSS.Input." + std::string(input) + ".Base.X").c_str(), 0u);
      params->Set(("DLSS.Input." + std::string(input) + ".Base.Y").c_str(), 0u);
    }
    params->Set("DLSS.Pre.Exposure", 1.0f);
    for (bool large_depth : {false, true}) {
      for (bool large_motion : {false, true}) {
        step("DLSS with low-resolution motion flag, display-sized depth %d and motion %d", large_depth, large_motion);
        params->Set("Depth", (large_depth ? display_depth : depth).resource.Get());
        params->Set("MotionVectors", (large_motion ? display_motion : motion).resource.Get());
        auto evaluate_frame = [&] { return evaluate(list.Get(), feature, params, nullptr) == NVNGX_RESULT_OK; };
        params->Set("Reset", 1);
        uniform(upscaled(frames[0], frames[0], 0, evaluate_frame), frames[0]);
        auto first_frame = upscaled(light, dark, 0, evaluate_frame, &start);
        params->Set("Reset", 0);
        auto second = upscaled(light, dark, 0, evaluate_frame, &moved);
        if (expect(!first_frame.empty() && !at_input.empty() && second.size() == at_input.size(), "missing moving frame"))
          expect(!apart(second, at_input), "moving frame differs from input-resolution reference");
      }
    }
    params->Set("Depth", depth.resource.Get());
    params->Set("MotionVectors", motion.resource.Get());
    params->Set("Reset", 1);
    step("DLSS without depth");
    params->Set("Depth", (ID3D12Resource *)nullptr);
    expect(evaluate(list.Get(), feature, params, nullptr) == NVNGX_RESULT_INVALID_PARAMETER, "DLSS ran without depth");
    expect(release(feature) == NVNGX_RESULT_OK, "DLSS was not released");
  }
  step("a Ray Reconstruction feature, where the denoiser is %s", ext->SupportsDenoisedUpscale() ? "there" : "not");
  unsigned int *denoiser = nullptr;
  auto made = create(list.Get(), NVNGX_FEATURE_RAYRECONSTRUCTION, params, &denoiser);
  expect(made == (ext->SupportsDenoisedUpscale() ? NVNGX_RESULT_OK : NVNGX_RESULT_FEATURE_NOT_SUPPORTED),
         "Ray Reconstruction's creation answered %#x", made);
  if (denoiser)
    release(denoiser);
  if (shipped) {
    DeleteFileW(snippet.c_str());
    denoiser = nullptr;
    made = create(list.Get(), NVNGX_FEATURE_RAYRECONSTRUCTION, params, &denoiser);
    expect(made == NVNGX_RESULT_FEATURE_NOT_SUPPORTED,
           "Ray Reconstruction's creation answered %#x for an application without nvngx_dlssd.dll", made);
    if (denoiser)
      release(denoiser);
  }
  destroy(params);
  expect(shutdown(device.Get()) == NVNGX_RESULT_OK, "NGX did not shut down");
  return verdict();
}
