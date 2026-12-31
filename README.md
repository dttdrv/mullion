<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/mullion-dark.svg">
  <img src="docs/mullion.svg" width="88" alt="">
</picture>

# Mullion

Mullion translates Direct3D 9, 10, 11 and 12 directly to Metal on Apple silicon. [Wine](https://www.winehq.org) runs the rest of the Windows game. Mullion is free, open source and forked from [DXMT](https://github.com/3Shain/dxmt).

[Download the alpha](https://github.com/dttdrv/mullion/releases) · [Games](https://github.com/dttdrv/mullion/wiki/Games) · [Report a problem](https://github.com/dttdrv/mullion/issues/new/choose) · [Documentation](https://github.com/dttdrv/mullion/tree/main/docs) · [Build from source](#building)

## Requirements

Choose the release for the copy of Wine that runs your game. On the same Mac you can have both ARM64 and x86_64 Wine.

| Wine running the game | Mullion release | macOS |
|---|---|---|
| [Stock ARM64 Wine](https://gitlab.winehq.org/wine/wine/-/merge_requests/12716) | v0.6-alpha or later | 27 or later. A local Wine build needs a [signed loader and a provisioning profile](https://list.winehq.org/hyperkitty/list/wine-devel@list.winehq.org/message/CKG5CEN2BE5VRXZ7O7NX4YUSBH3247WH/). |
| [CrossOver ARM64 Preview](https://www.codeweavers.com/blog/mjohnson/2026/7/31/crossover-preview-the-right-to-bear-arm64-on-mac) | v0.6-alpha or later | 26.5 or later. Create an ARM64 bottle for the game. Existing Intel bottles keep using Intel Wine. |
| x86_64 Wine or CrossOver under Rosetta | [v0.5.1](https://github.com/dttdrv/mullion/releases/tag/v0.5.1) | 15 or later, subject to that Wine build's requirements. Follow the [v0.5.1 instructions](https://github.com/dttdrv/mullion/blob/v0.5.1/README.md) for Direct3D 10 through 12. |

The rest of this guide covers v0.6-alpha on ARM64 Wine. A Windows game and its launcher can have different architectures.

| Windows game | Direct3D | What the prefix needs |
|---|---|---|
| ARM64 | 9 through 12 | Mullion's ARM64X DLLs. The game uses their native ARM64 code. |
| x64 | 9 through 12 | An x64 emulator such as FEX. The game uses the ARM64EC side of those DLLs. |
| 32-bit x86 | 9 through 11 | Wine's `i386-windows` files, a registered x86 emulator and Mullion's 32-bit DLLs. |

## Install

Close the games that use this Wine. Download `mullion-<version>.tar.gz` from the [release assets](https://github.com/dttdrv/mullion/releases), unpack it into an empty folder and open Terminal in the folder containing `install.sh`. Keep the installer and libraries together.

### Stock Wine

```sh
./install.sh "$HOME/wine-arm64" "$HOME/Games/example-prefix"
```

The first directory contains `bin/wine`. The second is an existing Wine prefix, the folder containing `drive_c`. You can name more prefixes on the same line.

The installer replaces the graphics libraries in **that Wine installation** and each prefix you name. Include every prefix you've installed Mullion into with that Wine. An older Direct3D DLL can fail to load against a newer bridge. To try it with one game, use a separate Wine and prefix.

To update or roll back, run the same command from a fresh copy of the desired release. The v0.6-alpha installer copies files directly. Release packages built from this tree check their libraries together before installation. If a copy or rename fails or you interrupt the installer, it restores the prior graphics files and reports any backups it couldn't restore. Wine's 32-bit setup and registry changes are separate.

After an incomplete v0.6-alpha install, a forced quit, power loss or failed restoration, reinstall the complete release with the same prefixes before starting Wine.

### CrossOver ARM64 Preview

```sh
./install.sh --crossover "My Games" "/Applications/CrossOver.app"
```

Use the bottle's name and the path to the Preview app you installed. The command gives that bottle its own graphics libraries under `~/Library/Mullion/Bottles` and leaves the app unchanged. Restart the bottle. Run the command again after a CrossOver update.

To undo the change, close the bottle and restore its `cxbottle.conf` from `cxbottle.conf.before-mullion`. The installer saves this backup on the first install, normally under `~/Library/Application Support/CrossOver/Bottles/<name>`. Keep a copy of any settings you changed since then.

### 32-bit games

The archive includes `i386-windows` for 32-bit games. Those DLLs use the same ARM64 Metal bridge in `aarch64-unix` as 64-bit games.

For stock Wine, check that `lib/wine/i386-windows` exists and that the 64-bit prefix has an x86 emulator. Wine looks it up under `HKLM\Software\Microsoft\Wow64\x86` in the 64-bit registry. If the emulator is present but `kernel32.dll` or `ntdll.dll` is missing from `drive_c/windows/syswow64`, the installer runs Wine's `Wow64Install`. Run the installer again if you add the emulator later.

When a stock Wine prefix uses `libwow64fex.dll`, Mullion's installer sets `FEX_X87REDUCEDPRECISION=1` if the value is absent. This lets FEX use 64-bit doubles for x87 arithmetic. If the game needs 80-bit results, set the value to `0` under `HKLM\System\CurrentControlSet\Control\Session Manager\Environment`.

### First launch

If macOS blocks `winemetal.so`, check that the archive is from [Mullion's releases](https://github.com/dttdrv/mullion/releases) before allowing it in [System Settings > Privacy & Security](https://support.apple.com/en-us/102445). Launch the game again. Mullion builds shaders and Metal pipelines as the game needs them. Later launches can reuse the disk caches.

## Games and bug reports

Post working titles in [Game reports](https://github.com/dttdrv/mullion/discussions/categories/game-reports). Each completed report updates the [Games table](https://github.com/dttdrv/mullion/wiki/Games). See [Results](https://github.com/dttdrv/mullion/wiki/Results) for earlier comparisons and screenshots.

| Problem | What helps reproduce it |
|---|---|
| [Crash or hang](https://github.com/dttdrv/mullion/issues/new?template=1-application.yml) | The last working step and the per-DLL logs. On a crash, GPU fault or device removal, look for `<game>.flight` in `~/Library/Logs/Mullion`. |
| [Missing or flickering graphics](https://github.com/dttdrv/mullion/issues/new?template=1-application.yml) | The Direct3D version, exact scene and settings. For a flicker, a short clip can show which frames lost the effect. |
| [Slow or uneven frames](https://github.com/dttdrv/mullion/issues/new?template=2-performance.yml) | The same route and resolution on both builds. Say whether the first run was slower than the second. |

Set `MULLION_LOG_PATH` to an existing directory the Windows process can open. Save the logs before running the same game again. [Debugging](docs/DEBUGGING.md) explains how to record frame times and [isolate a bad frame](docs/DEBUGGING.md#9-reduce-the-problem-to-a-test).

## What it supports

| API | Feature level or shader model | Notes |
|---|---|---|
| Direct3D 12 | up to 12_2 | 64-bit games only. [How Mullion selects the Metal command queue](docs/ARCHITECTURE.md#metal-3-and-metal-4). |
| Direct3D 11 | up to 11_1 | The game has to [request 11_1](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-d3d11createdevice). The default list starts at 11_0. |
| Direct3D 10 and 10.1 | 10_1 | Runs on the Direct3D 11 backend. |
| Direct3D 9 and 9Ex | Shader models 1 to 3 | Draws through the Direct3D 11 backend, including the fixed-function pipeline. Point size is limited to one pixel, and 9Ex cannot share textures between programs. |

See [Direct3D 12 feature support](docs/COMPATIBILITY.md) for ray tracing, sparse resources, multisampling, shader models and emulated features. [MetalFX](docs/ARCHITECTURE.md#metalfx) covers DLSS requests for upscaling, denoising and frame generation. These depend on the game, GPU and macOS version.

Planned work is tracked in the [roadmap](https://github.com/dttdrv/mullion/discussions/categories/announcements).

## How it is checked

| Question | Evidence |
|---|---|
| Did the GPU produce the right result? | [Direct3D tests](tests) render or compute a result, read it back and compare it with the API contract. The shader tests also check generated AIR with Apple's verifier. |
| Would the test catch a regression? | [Fault patches](tests/breaks) reintroduce a specific error. A useful test fails for that reason and passes again with the original code. |
| How does Mullion compare with other implementations? | [Conformance results](tests/conformance) record individual verdicts from [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) and [Wine](https://gitlab.winehq.org/wine/wine). A missing suite has no recorded result. |
| Did the whole frame get faster? | [Compare complete runs](docs/TESTING.md#10-performance) and use the [performance probes](tests/perf) to find which work changed. |

[Follow a draw](docs/ARCHITECTURE.md#following-a-draw) from Direct3D 9, 10, 11 or 12 to the commands they share. [Testing](docs/TESTING.md#checking-a-shared-draw) shows how to check both recording paths.

## Settings

Put [`mullion.conf`](https://github.com/dttdrv/mullion/blob/main/mullion.conf) in the game's working directory or point `MULLION_CONFIG_FILE` at it. The file lists per-game options, including `dxgi.asyncPresent`, `router.d3d9` and `dxgi.customVendorId`. [Configuration](docs/DEBUGGING.md#3-check-the-configuration) explains how to check which options the game read.

| To do this | Set this variable | Effect |
|---|---|---|
| Collect logs | `MULLION_LOG_PATH=<folder>` | Write one log per DLL. Use an existing Windows path. |
| Trace GPU work | `MULLION_TRACE_GPU=1` | Enable [GPU tracing](docs/tracing.md). |
| Try the [experimental queue](docs/ARCHITECTURE.md#metal-3-and-metal-4) for Direct3D 9, 10 and 11 | `MULLION_D3D11_METAL4=1` | Request Metal 4 on supported systems. Leave it unset to use Metal 3. |
| Compare Direct3D 12 queues | `MULLION_D3D12_METAL4=0` | Use Metal 3 on a machine that would otherwise use Metal 4. |
| Present asynchronously | `MULLION_ASYNC_PRESENT=1` | With VSync off, show the newest completed frame from a separate queue. This can add latency when the GPU limits frame rate. |
| Let a game choose another renderer | `MULLION_ROUTER_D3D9=0` | Refuse Direct3D 9 device creation. |
| Move the shader and pipeline caches | `MULLION_CACHE_ROOT=<folder>` | Use an absolute macOS path without `.` or `..` path components. |
| Enable NVAPI and NGX | `MULLION_ENABLE_NVEXT=1` | Request the NVIDIA extensions for a 64-bit game. See [what this changes in the prefix](docs/COMPATIBILITY.md#metalfx-and-ngx). |

## Building

Build on an Apple silicon Mac with [Meson](https://mesonbuild.com) 1.3 or later, Xcode with the macOS 26.4 SDK or later and the Metal toolchain. Put [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) with Clang 23 on `PATH`.

| Variable | What it points to |
|---|---|
| `LLVM_PREFIX` | An arm64 [LLVM](https://github.com/llvm/llvm-project) 23 installation with headers, static libraries and `bin/llvm-config`. |
| `CLANG_PREFIX` | The installation containing macOS Clang 23 in `bin/`. Leave this unset if it is part of `LLVM_PREFIX`. |
| `WINE_BUILD` | A stock ARM64 Wine build directory configured with `--enable-archs=arm64ec,aarch64,i386`. [CI's setup](.github/actions/setup/action.yml) lists the build targets. |

```sh
git submodule update --init
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
export CC_FOR_BUILD="${CLANG_PREFIX:-$LLVM_PREFIX}/bin/clang"
export CXX_FOR_BUILD="${CLANG_PREFIX:-$LLVM_PREFIX}/bin/clang++"
meson setup build --cross-file build-arm64ec.txt \
  -Dnative_llvm_path="$LLVM_PREFIX" -Dwine_build_path="$WINE_BUILD" \
  -Denable_nvapi=true -Denable_nvngx=true \
  --buildtype release --prefix "$PWD/install"
meson install -C build
meson setup build-win32 --cross-file build-win32.txt \
  -Denable_d3d12=false -Dwine_build_path="$WINE_BUILD" \
  --buildtype release --prefix "$PWD/install"
meson install -C build-win32
cp install.sh install/
```

Run the [installer](#install) from `install/`. The source installer accepts builds with optional components disabled and has no release checksum. Start with an empty `install/` and build both architectures from the same revision. If you drop a component, use a clean Wine and prefix so an older DLL cannot remain in use.

The local build produces an unsigned `nvngx.dll`. For games that verify the NGX signature, use the official release.

For a change to Mullion, add `-Denable_tests=true -Db_ndebug=false` to the build you want to test. [Testing](docs/TESTING.md) covers shader compilers and running the suite.

## Community

Use the [Discord server](https://discord.gg/azNpVAj34r) for quick questions and troubleshooting. File bugs as [issues](https://github.com/dttdrv/mullion/issues/new/choose) so they do not get buried in chat, and post working titles in [Game reports](https://github.com/dttdrv/mullion/discussions/categories/game-reports).

## Contributing

Read [CONTRIBUTING.md](CONTRIBUTING.md) before opening a pull request or a detailed bug report. Code conventions are in [CODE.md](docs/CODE.md), and [ARCHITECTURE.md](docs/ARCHITECTURE.md) outlines the codebase. Ask development questions in [Q&A](https://github.com/dttdrv/mullion/discussions/categories/q-a). Report Mullion bugs in this repository.

## Credits

Mullion is built on [DXMT](https://github.com/3Shain/dxmt) by Feifan He and CodeWeavers, forked from commit [`7c8dee1`](https://github.com/3Shain/dxmt/commit/7c8dee1c2d73415301ceb7d1fa810861cef4cd67) (16 September 2026). DXMT provides the Direct3D 10 and 11 foundation, the DXBC shader converter, and the Metal bridge. The DXIL front end and most of Direct3D 12 were written for Mullion.

Many features and fixes in Mullion come from [aaf2tbz](https://github.com/aaf2tbz), [partprogramming09](https://github.com/partprogramming09), [OmniTroid](https://github.com/OmniTroid), [cyyever](https://github.com/cyyever), [wehnnit](https://github.com/wehnnit), [JoseHuertasDev](https://github.com/JoseHuertasDev), [masterhej](https://github.com/masterhej), [catalinb13](https://github.com/catalinb13), and the rest of the [contributors](https://github.com/dttdrv/mullion/graphs/contributors), along with everyone who tested games and filed reports.

Thanks also to [DXVK](https://github.com/doitsujin/dxvk) (via DXMT's utility code), [Wine](https://www.winehq.org), [LLVM](https://llvm.org), Microsoft's [DirectX specifications](https://microsoft.github.io/DirectX-Specs/) and [DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler), Apple's [Metal documentation](https://developer.apple.com/documentation/metal), [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton), and [Mesa](https://www.mesa3d.org).

## License

Licensed under the [GNU Lesser General Public License](LICENSE) v2.1 or later, matching DXMT. DXMT's notice is in [docs/licenses/dxmt.txt](docs/licenses/dxmt.txt), and [docs/licenses/dxmt-mit.txt](docs/licenses/dxmt-mit.txt) carries the MIT license covering DXMT releases up to v0.80.
