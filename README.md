<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/mullion-dark.svg">
  <img src="docs/mullion.svg" width="88" alt="">
</picture>

# Mullion

Mullion translates Direct3D 9, 10, 11, and 12 directly to Metal, without Vulkan in between, so 64-bit and 32-bit Windows games can run on Apple silicon Macs through ARM64 [Wine](https://www.winehq.org). It is free, open source, and forked from [DXMT](https://github.com/3Shain/dxmt).

Mullion handles graphics only; Wine runs the rest of the game. It is still in alpha: download builds from [releases](https://github.com/dttdrv/mullion/releases) and file broken games as [issues](https://github.com/dttdrv/mullion/issues/new/choose).

## Requirements

- An Apple silicon Mac with ARM64 Wine. [Stock Wine](https://gitlab.winehq.org/wine/wine/-/merge_requests/12716) requires macOS 27, and [CrossOver's ARM64 Preview](https://www.codeweavers.com/blog/mjohnson/2026/7/31/crossover-preview-the-right-to-bear-arm64-on-mac) requires macOS 26.5. Mullion has been run with stock Wine on macOS 27.
- x86_64 Wine and CrossOver under Rosetta need [v0.5.1](https://github.com/dttdrv/mullion/releases/tag/v0.5.1). Later releases only install into ARM64 Wine.
- If you build Wine yourself, [it needs a signed loader and a provisioning profile](https://list.winehq.org/hyperkitty/list/wine-devel@list.winehq.org/message/CKG5CEN2BE5VRXZ7O7NX4YUSBH3247WH/).
- For x64 and 32-bit x86 games, an emulator such as FEX installed in the Wine prefix. Native ARM64 games load the ARM64 side of Mullion's ARM64X DLLs. x64 games load the ARM64EC side.
- For 32-bit Direct3D 9, 10 and 11 games, Wine also needs its `i386-windows` files and an x86 emulator registered under `HKLM\Software\Microsoft\Wow64\x86` in the 64-bit registry. The 32-bit DLLs share the same ARM64 Metal bridge. Direct3D 12 requires a 64-bit game.
- 32-bit games do much of their math on the x87 unit, which FEX emulates in software at 80 bits by default. The installer sets `FEX_X87REDUCEDPRECISION=1` in the prefix, so FEX uses 64-bit doubles, which is much faster. If a program needs the exact 80-bit results, set the value to `0` under `HKLM\System\CurrentControlSet\Control\Session Manager\Environment`. The installer keeps a value that is already there.

## Install

1. Unpack the release archive. For 32-bit games, check that it contains both `i386-windows` and `aarch64-unix`.
2. Close any running games.
3. In Terminal, run the installer from the unpacked folder. Use the directory containing `bin/wine` and name any existing prefixes you want to update.

   ```sh
   ./install.sh "$WINE_ROOT" "$WINEPREFIX"
   ```

4. For a prefix that already has an x86 emulator, the installer runs Wine's `Wow64Install` if the 32-bit system files are missing. If you add the emulator later, run the installer again.
5. Launch the game. On the first run, macOS blocks `winemetal.so`; allow it under System Settings > Privacy & Security, then launch the game again.

The first launch of a game converts its shaders and builds Metal pipelines, which can take a minute in large titles. Both caches are saved to disk so later launches reuse them.

To update Mullion, run the same command from the new release archive. The [Install](https://github.com/dttdrv/mullion/wiki/Install) wiki page explains what `install.sh` modifies, how to revert it, and how to install manually.

## Games and bug reports

Check [Games](https://github.com/dttdrv/mullion/wiki/Games) for tested titles, and post working games in [Game reports](https://github.com/dttdrv/mullion/discussions/categories/game-reports). Benchmark comparisons and screenshots live on the [Results](https://github.com/dttdrv/mullion/wiki/Results) wiki page.

If a game crashes, hangs, or renders incorrectly, open an [issue](https://github.com/dttdrv/mullion/issues/new/choose) and attach logs. Launch the game with `MULLION_LOG_PATH=<folder>` to write per-DLL logs into that folder. On crashes, GPU faults, or device removal, Mullion also writes `<game>.flight` to `~/Library/Logs/Mullion`; attach that file as well.

## What it supports

| API | Feature level | Notes |
|---|---|---|
| Direct3D 12 | up to 12_2 | Uses Metal 4 on M3 and later with macOS 26+, and Metal 3 everywhere else (`MULLION_D3D12_METAL4=0` forces Metal 3). 64-bit games only. |
| Direct3D 11 | 11_1 | |
| Direct3D 10 and 10.1 | 10_1 | Runs on the Direct3D 11 backend. |
| Direct3D 9 and 9Ex | | New in v0.6-alpha. Shader models 1 to 3 and the fixed-function pipeline, drawn through the Direct3D 11 backend. Points are always one pixel wide, and 9Ex cannot share textures between programs. |

Direct3D 12 capabilities:

| Feature | Support | Notes |
|---|---|---|
| Feature level | 12_2 | 12_0 and above require macOS 26.4+ for Metal placement sparse resources; earlier macOS versions report 11_1. |
| Shader model | 6.8 | DXBC and DXIL compile directly to Apple AIR through LLVM. |
| Resource binding | Tier 3 | |
| Resource heaps | Tier 2 | |
| Tiled and reserved resources | Tier 4 | Requires macOS 26.4+ (`d3d12.tiledResources = False` disables). |
| Conservative rasterization | Tier 3 | Emulated via a mesh shader. Counts toward 12_2 by default; direct capability queries report unsupported unless `d3d12.reportEmulatedFeatures = True`. |
| Variable rate shading | Tier 2 | Emulated in pixel shaders (up to 2x2 coarse pixels, 16x16 tiles). Direct queries report unsupported unless `d3d12.reportEmulatedFeatures = True`. |
| Ray tracing | Tier 1.1 | `MULLION_D3D12_RAYTRACING=0` disables it (and drops feature level below 12_2) for games that break when ray tracing is exposed. |
| Mesh and amplification shaders | Tier 1 | |
| Sampler feedback | Tier 1.0 | Emulated; direct queries report unsupported unless `d3d12.reportEmulatedFeatures = True`. |
| Programmable sample positions | Tier 1 | |
| Depth bounds test | Yes | Hardware on M5+, pixel shader fallback on earlier Apple GPUs. |
| Tessellation, geometry shaders, stream output | Yes | Includes stream output after tessellation. |
| Pipeline libraries, enhanced barriers, planar video formats, D3D11On12 | Yes | |
| Writable MSAA textures | M5 and later | Shaders write to an array-texture copy synchronized at barriers. M1 to M4 cap hardware MSAA at 4 samples, which cannot round-trip 8-sample shader writes, so they report unsupported. |
| Relaxed format casting | Yes | Cross-family compressed texture casts sync through twin textures at copies and barriers (`CastingFullyTypedFormatSupported` is M5 and later). |
| View instancing | Tier 1 | Emitted as one draw per view. |
| DLSS on MetalFX | Opt-in | Maps Super Resolution to MetalFX temporal upscaling, Ray Reconstruction to its denoiser, and Frame Generation to its frame interpolator (macOS 27). Enable with `dxgi.customVendorId = 10de` in `mullion.conf` or `MULLION_ENABLE_NVEXT=1`. |

Planned work is tracked in the [roadmap](https://github.com/dttdrv/mullion/discussions/categories/announcements).

## How it is checked

| Suite | Size | What it checks |
|---|---|---|
| Mullion's own tests | over 900 tests | Runs Direct3D workloads on the GPU and validates readback against the specification; converted shaders also run through Apple's AIR verifier. |
| Deliberate faults | over 1,400 patches | Injects a single fault into the code and verifies that a test catches the exact resulting failure. |
| [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) suite | 575 test functions (444 passing) | Runs vkd3d-proton's Direct3D 12 tests against Mullion and records every verdict. |
| [Wine](https://gitlab.winehq.org/wine/wine) suite | 327 test functions (304 passing) | Runs Wine's Direct3D 10, 11, 12, and DXGI tests and records every verdict. |
| Wine's Direct3D 9 tests | 235 test functions (222 passing) | Runs the 32-bit build of Wine's Direct3D 9 tests through FEX. |

The tests live in [`tests`](tests), the fault patches in [`tests/breaks`](tests/breaks), and the conformance records in [`tests/conformance`](tests/conformance). [TESTING.md](docs/TESTING.md) documents what each suite proves and what it does not.

## Settings

- `MULLION_LOG_PATH=<folder>`: writes per-DLL logs into `<folder>` for bug reports.
- `MULLION_TRACE_GPU=1` (and other `MULLION_TRACE_*` flags): enables targeted subsystem tracing; see [docs/tracing.md](docs/tracing.md).
- `MULLION_D3D12_METAL4=0`: forces Direct3D 12 onto Metal 3.
- `MULLION_ASYNC_PRESENT=1`: shows the newest finished frame from a separate queue when VSync is off, so a fast game doesn't wait for the display (or set `dxgi.asyncPresent = True` in `mullion.conf`). It can add latency when the GPU sets the frame rate.
- `MULLION_ROUTER_D3D9=0`: makes Mullion refuse Direct3D 9, so a game can pick another renderer (or set `router.d3d9 = False` in `mullion.conf`).
- `MULLION_CACHE_ROOT=<folder>`: keeps the shader and pipeline caches in another folder. The path has to be absolute.
- `MULLION_ENABLE_NVEXT=1`: exposes an NVIDIA adapter and NVAPI/DLSS support (or set `dxgi.customVendorId = 10de` per game in `mullion.conf`).

Every config file option is documented in [`mullion.conf`](mullion.conf) and on the [Settings](https://github.com/dttdrv/mullion/wiki/Settings) wiki page.

## Building

Building requires macOS, [Meson](https://mesonbuild.com) 1.3 or later, Xcode with the macOS 26.4 SDK and Metal toolchain, [LLVM](https://github.com/llvm/llvm-project) 23 with Clang, static libraries and `llvm-config`, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) with Clang 23 on `PATH`, and a Wine build tree.

Set `LLVM_PREFIX` to the arm64 LLVM 23 installation and `WINE_BUILD` to the stock ARM64 Wine build directory. Configure Wine with `--enable-archs=arm64ec,aarch64,i386` for both builds.

```sh
git submodule update --init
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
export CC_FOR_BUILD="$LLVM_PREFIX/bin/clang" CXX_FOR_BUILD="$LLVM_PREFIX/bin/clang++"
meson setup build --cross-file build-arm64ec.txt \
  -Dnative_llvm_path="$LLVM_PREFIX" -Dwine_build_path="$WINE_BUILD" \
  --buildtype release --prefix "$PWD/install"
meson install -C build
meson setup build-win32 --cross-file build-win32.txt \
  -Denable_d3d12=false -Dwine_build_path="$WINE_BUILD" \
  --buildtype release --prefix "$PWD/install"
meson install -C build-win32
```

`install/` matches the layout of a release archive. See [TESTING.md](docs/TESTING.md) for building and running the test suite.

## Community

Use the [Discord server](https://discord.gg/azNpVAj34r) for quick questions and troubleshooting. File bugs as [issues](https://github.com/dttdrv/mullion/issues/new/choose) so they do not get buried in chat, and post working titles in [Game reports](https://github.com/dttdrv/mullion/discussions/categories/game-reports).

## Contributing

Read [CONTRIBUTING.md](CONTRIBUTING.md) before opening a pull request or a detailed bug report. Code conventions are in [CODE.md](docs/CODE.md), and [ARCHITECTURE.md](docs/ARCHITECTURE.md) outlines the codebase layout. Ask development questions in [Q&A](https://github.com/dttdrv/mullion/discussions/categories/q-a). Report Mullion bugs here, not upstream to DXMT.

## Credits

Mullion is built on [DXMT](https://github.com/3Shain/dxmt) by Feifan He and CodeWeavers, forked from commit [`7c8dee1`](https://github.com/3Shain/dxmt/commit/7c8dee1c2d73415301ceb7d1fa810861cef4cd67) (16 September 2026). DXMT provides the Direct3D 10 and 11 foundation, the DXBC shader converter, and the Metal bridge; the DXIL front end and most of Direct3D 12 were written for Mullion.

Many features and fixes in Mullion come from [aaf2tbz](https://github.com/aaf2tbz), [partprogramming09](https://github.com/partprogramming09), [OmniTroid](https://github.com/OmniTroid), [cyyever](https://github.com/cyyever), [wehnnit](https://github.com/wehnnit), [JoseHuertasDev](https://github.com/JoseHuertasDev), [masterhej](https://github.com/masterhej), [catalinb13](https://github.com/catalinb13), and the rest of the [contributors](https://github.com/dttdrv/mullion/graphs/contributors), along with everyone who tested games and filed reports.

Thanks also to [DXVK](https://github.com/doitsujin/dxvk) (via DXMT's utility code), [Wine](https://www.winehq.org), [LLVM](https://llvm.org), Microsoft's [DirectX specifications](https://microsoft.github.io/DirectX-Specs/) and [DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler), Apple's [Metal documentation](https://developer.apple.com/documentation/metal), [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton), and [Mesa](https://www.mesa3d.org).

## License

Licensed under the [GNU Lesser General Public License](LICENSE) v2.1 or later, matching DXMT. DXMT's notice is in [docs/licenses/dxmt.txt](docs/licenses/dxmt.txt), and [docs/licenses/dxmt-mit.txt](docs/licenses/dxmt-mit.txt) carries the MIT license covering DXMT releases up to v0.80.
