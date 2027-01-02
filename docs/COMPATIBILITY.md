# Direct3D 12 feature support

Start with the [Wine and game requirements](../README.md#requirements). Mullion can report
[feature level](https://learn.microsoft.com/en-us/windows/win32/direct3d12/hardware-feature-levels) 12_2 and still
answer that an individual feature is unavailable. The [device](../src/d3d12/d3d12_device.cpp) makes both decisions.
If an option is missing in a game, check the feature itself and the [emulated features](#emulated-features) below.

## What the game can request

Mullion supports shader model 6.8. [airconv](../src/airconv) translates DXBC and DXIL to Apple AIR through LLVM.
All four APIs use [one renderer](ARCHITECTURE.md#metal-4). The native Metal 4 path needs macOS 26 and an M1 or later.
The experimental macOS 15 path uses Metal 3.2 and lacks placement sparse resources. Check the Wine host separately.

| Feature | Upper limit | What can affect it |
|---|---|---|
| Feature level | 12_2 | Levels 12_0 and above require tiled resources. Builds with `MULLION_NO_PRIVATE_API` lack output merger logic operations and stop at 11_0. |
| Tiled and reserved resources | Tier 4 | Metal needs placement sparse resources and [64 KiB tiles](https://learn.microsoft.com/en-us/windows/win32/direct3d12/constants), available with Metal 4 on supported Macs. See [placement support](ARCHITECTURE.md#metal-4). Without them, or with `d3d12.tiledResources = False`, the maximum feature level is 11_1 or below. |
| Ray tracing | Tier 1.1 | On M1 and M2 a compute shader builds and traverses the scene. Verification on those GPUs is pending. `MULLION_D3D12_RAYTRACING=0` disables ray tracing and limits the feature level to 12_1 or below. |
| View instancing | Tier 1 | Mullion issues one draw per view. |
| Depth bounds test | Supported | Native depth bounds need Metal 4 and Apple10 or later. The pixel shader path is enabled by default through `d3d12.emulateDepthBounds`. |
| Writable multisample textures | [Eight hardware samples](../src/mullion/mullion_format.hpp) required | Shader writes use an array texture synchronized at barriers. Four hardware samples cannot preserve eight distinct writes. |
| Relaxed format casting | Supported | A game can declare a [list of view formats](#texture-views). The separate `CastingFullyTypedFormatSupported` query requires Apple10 or later. |

Mullion also reports resource binding tier 3, resource heap tier 2, mesh shaders tier 1 and programmable sample
positions tier 1. It supports amplification and geometry shaders, tessellation, stream output after tessellation,
pipeline libraries, enhanced barriers, planar video formats and D3D11On12.

## Texture views

A game can upload a texture before creating a view that interprets the bytes in another format.
The [declared formats](https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting) tell
[Mullion](../src/d3d12/d3d12_texture.cpp) which views the game can create later. Uncompressed views share one
texture. For block-compressed formats that need separate textures, Mullion prepares them at resource creation
and keeps them in sync at copies and barriers.

When reporting [stale pixels after a format change](https://github.com/dttdrv/mullion/pull/673), include the
order of the upload, view creation and any partial writes. A useful check reads back both the changed region and
the untouched bytes. See the [numeric](../tests/d3d12/d3d12_castable_formats.cpp) and
[block-compressed](../tests/d3d12/d3d12_block_casts.cpp) format tests.

## Emulated features

Mullion counts these three implementations when choosing a feature level. By default it answers **unsupported** when a game asks for them individually. To expose them to those queries, set `d3d12.reportEmulatedFeatures = True` in [mullion.conf](../mullion.conf).

| Feature | Upper limit | Implementation |
|---|---|---|
| Conservative rasterization | Tier 3 | Mesh shader |
| Variable rate shading | Tier 2 | Pixel shader, up to 2×2 coarse pixels and a 16×16 tile size |
| Sampler feedback | Tier 1.0 | One `R32_UINT` texel per mip region of the paired texture |

## MetalFX and NGX

Mullion translates DLSS requests to [MetalFX](ARCHITECTURE.md#metalfx). Super Resolution, Ray Reconstruction and
Frame Generation each have their own requirements for game libraries, macOS and the GPU.

For a 64-bit game, set `dxgi.customVendorId = 10de` in its section of [mullion.conf](../mullion.conf) to present
an NVIDIA adapter and enable the extensions. You can also set `MULLION_ENABLE_NVEXT=1` for the process.
The environment variable takes precedence over the vendor setting for enabling extensions.

In a 32-bit process, `MULLION_ENABLE_NVEXT=1` selects the NVIDIA adapter identity unless you choose a
different vendor in the configuration. The 64-bit NGX library stays unloaded and the process leaves
the prefix's shared driver settings alone.

With the extensions enabled, [DXGI](../src/dxgi/dxgi.cpp) writes the NGX library paths to the Wine prefix's
registry and adds Mullion's NGX signing certificate to that prefix's Local Machine root certificate store.
These changes affect other programs in the prefix. Setting `MULLION_ENABLE_NVEXT=0` skips this setup for the
process and leaves previous entries in place. Use a separate prefix or bottle to keep the changes local to a game.

[Running the tests](TESTING.md) · [Collecting logs](DEBUGGING.md) · [Back to installation](../README.md#install)
