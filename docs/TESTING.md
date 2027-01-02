# Testing

This document describes how Mullion's tests are built, written, run and reported. The rules for when a change needs a
test are in [CODE.md 6.1](CODE.md#6-tests), and what a pull request reports is in [CONTRIBUTING.md
3](../CONTRIBUTING.md#3-showing-that-it-works). The suite is being reworked, and this document follows it:
what it says of a command is what the command does today.

## 1. What each check shows

Each kind of check establishes something different, and none stands in for another.

- A host test checks code that runs without the GPU, such as parsing, arithmetic or ownership. It does not show
  that the GPU path is correct.
- A shader conversion check shows that the converter produced valid output. A shader that compiles has not been
  shown to compute the right result.
- A Direct3D test runs the API on the GPU and reads the result back. It shows what was rendered or computed, not
  what a window displayed.
- A presentation test shows what reached the screen through the presentation path it names.
- A conformance run executes another project's Direct3D tests against Mullion
  ([section 9](#9-conformance-coverage-and-faults)).
- A performance run measures time, and means something only when the output it measured was correct
  ([section 10](#10-performance)).

What a contributor without a Mac can build and run: nothing, since every part builds with Xcode's Metal toolchain, on
macOS. The pull request then lists the checks still missing, as [CONTRIBUTING.md
3.6](../CONTRIBUTING.md#3-showing-that-it-works) describes, and they are run on a Mac: the draft's description lists
them under what was not run.

## 2. Building the tests

The tests build with the rest of Mullion, as described in the [README](../README.md#building), with the test options
added: `-Denable_tests=true`, and `-Db_ndebug=false` for the assertions of 2.1. The Direct3D tests also need Microsoft's
shader compilers ([section 4](#4-shader-compilers-and-generated-shaders)).

**2.1 Build with assertions enabled.** Correctness runs use a build in which assertions are compiled in, in every
component the change reaches. The effective build options are what count, not the name of the build directory. Meson
controls assertions with its [`b_ndebug`](https://mesonbuild.com/Builtin-options.html) option, separately from the build
type.

**2.2 Build every variant the change reaches.** A change is built for each ABI it reaches ([CODE.md
7.4](CODE.md#7-form)). A combination that is not built is reported as not built.

**2.3 Build first, then run.** Building and installing finish before tests run, and nothing replaces the libraries under
test while they run. A test that loads a library from a build in progress shows nothing about either build.

**2.4 Build a pull request for local draws.** For an open pull request from this repository to `main`, CI can
build the exact head and the result of merging it into the current `main`. Both use the same Mac and Clang 23,
with assertions, NVAPI and NGX enabled. Set `pr` and fetch both commits before running these commands.

```sh
repo=dttdrv/mullion
head=$(gh pr view "$pr" --repo "$repo" --json headRefOid --jq .headRefOid) || exit 1
base=$(gh api "repos/$repo/git/ref/heads/main" --jq .object.sha) || exit 1
tree=$(git merge-tree --write-tree "$base" "$head") || exit 1
request="$pr $head $base $tree"
# optionally append exact GPU test names, separated by spaces
# request="$request d3d9_omni_misc d3d12_draws_dxbc d3d12_draws_dxil"
gh workflow run ci.yml --repo "$repo" --ref main -f smoke="$request"
```

Check that the dispatch succeeded at `$base`. Set `run` and `attempt` to its run ID and attempt number.
Download its `smoke-<run>-<attempt>` archive, compare its SHA-256 with GitHub's artifact digest and
extract it to an empty `$directory`. From the reviewed workflow checkout verify both builds before using either.

```sh
bash .github/smoke.sh verify "$directory" "$request" "$base $run $attempt"
```

Each `source` file lists the commit, tree and parents. The integration commit exists only in this run.
With test names in the request, each build contains its own Windows programs and test definitions.
Use exact Meson names, including the `_dxbc` or `_dxil` suffix where present. Both revisions must register
each named test. Run `tests/run.py` from the reviewed checkout with `--build "$directory/head"`, then with
`--build "$directory/integration"`. Each build supplies its own arguments, environment and timeouts.
Wine and the shader compilers still come from the test machine.

You can also request `d3d9_perf_probe`, `d3d11_perf_probe` or `d3d12_perf_probe`. These are standalone
Meson targets. Use their executables under each build's `tests/perf/` with `tests/perf/perf_probe.py`
([section 10](#10-performance)). They do not appear in the functional test list.

With just the four fields the archive contains the libraries alone. Add `--build "$programs"` after each
build to supply separately verified programs. Run the same cases with `--fresh` on both GPU families.
Check both tips again before reporting the result. Leave the whole input empty for normal CI.

## 3. A clean environment

Tests run in a Wine installation and a Wine prefix used for nothing else. Both start without other graphics libraries or
DLL overrides, and every addition is recorded: the Mullion build, the shader compilers and the fixtures. Mullion is
installed into the Wine installation as well as the prefix, so a fresh prefix alone is not a clean environment:
`tests/run.py` installs the build's libraries into the Wine it is given before it runs anything (`--no-install` leaves
that Wine as it is), and makes the prefix when it is missing (`--prefix`, by default `tests-prefix` in the build).

Use [stock ARM64 Wine](../README.md) with its signed loader and matching provisioning profile. Building the DLLs
and running host checks do not require a working Wine loader. A successful build alone says nothing about whether
Wine starts or which DLLs it loads. Use `tests/run.py --clone` to install into a separate copy.

Build with [build-arm64ec.txt](../build-arm64ec.txt). Native ARM64 programs load the ARM64 view of the DLLs.
For an x64 program, Wine needs an emulator such as FEX and loads the ARM64EC view of those same DLLs.

For x86, build the [32-bit DLLs](../README.md#building) with `-Denable_tests=true` as well. Install both architectures
from the same revision into one archive. Run `install.sh` on an isolated Wine and prefix with an x86 emulator.
Use `tests/run.py --build build-win32 --wine "$WINE_ROOT" --prefix "$WINEPREFIX" --no-install --fresh` with
the desired test names. The i386 build relies on the existing ARM64 Unix bridge in that Wine.
The runner reads emulators from `HKLM\Software\Microsoft\Wow64` in the 64-bit registry. Check the loaded
modules with `WINEDEBUG=-all,+loaddll` and report which path ran.
A host check cannot cover a Windows test the runner skipped.

For 32-bit Direct3D 12, start with `d3d12_pipeline_statistics`, `d3d12_draws` and `d3d12_present`.
Check both shader front ends, the pixels and the process exit status. A clear colour alone can survive a missing draw.
An exit failure after a successful readback still fails the run. Run
`d3d12_resource_map`, `d3d12_descriptor_ranges`, `d3d12_heap_release_in_flight` and `d3d12_groupsync`
against the same libraries. The last test reads the converted bytes through the bridge because the
converter can allocate them outside the guest's address range. A missing device interface must reach
the caller. A required draw that fails to create its device is a failure.

A result is traced to the source that produced it by what the pull request states, since the runner does not record what
it loaded yet: the source revision and any local changes, the build options, the Wine version, and for each test
executable, library and shader compiler loaded, its resolved path, its content hash and the build that produced it, with
the effective DLL overrides and runtime options.

### Checking Causeway

Use a separate ARM64 Wine installation and a fresh 64-bit prefix with WoW64. The installer writes to both.
The test runner also adds shader compilers and updates the prefix's display settings. Leave game prefixes alone.

Run `./build.sh dual` in the [Causeway checkout](https://github.com/dttdrv/causeway). Set `CAUSEWAY` to
`dual/causeway` under the build directory it prints. Follow `readme.txt` there to install both CPU modules
and the Unix bridge in the test prefix. Keep Wine's standard Z: mapping.

Set `MULLION` to the unpacked Mullion build containing both ARM64 and i386 libraries. Set `COMPILERS` to
the directory containing the x64 and x86 [shader compilers](#4-shader-compilers-and-generated-shaders).
Put LLVM-MinGW's x86_64 and i686 C++ compilers on PATH, then run these commands from the Mullion checkout.

```sh
"$MULLION/install.sh" "$WINE_ROOT" "$WINEPREFIX"
python3 tests/causeway.py --wine "$WINE_ROOT" --prefix "$WINEPREFIX" \
  --causeway "$CAUSEWAY" --mullion "$MULLION" --compilers "$COMPILERS" --out build/causeway
```

Expect five passes per architecture. There is one draw test each for Direct3D 9, 10 and 11. Direct3D 12 runs
its draw test with DXIL and DXBC. The command checks the installed files and the modules each program loads.
Each guest's log is beside its executable in `build/causeway/x86_64` or `build/causeway/i386`.

## 4. Shader compilers and generated shaders

Tests compile HLSL with Microsoft's compilers: the DXBC compiler, available through
[Winetricks](https://github.com/Winetricks/winetricks), and the DXIL compiler from
[DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler). A compiler counts as present when it
matches the architecture of the test process, loads, and compiles every profile the tests use: `tests/compilers.py`,
described below, fetches them for arm64, x64 and x86. A missing compiler is missing coverage, never a pass.

`tests/compilers.py <build>/tests-compilers` downloads both, once, from Microsoft's releases (DXC's release and the
Windows SDK's `Redist\D3D`, at the versions and SHA-256 hashes it pins), for arm64, x64 and x86. `run.py` puts those of
the machines the Wine runs into the prefix: from `--compilers <directory>` when given, which replaces the prefix's,
or else from the first build's `tests-compilers` and a Wine's own `share/wine/shadercompilers`, for what the prefix
lacks. A test whose compiler the prefix lacks for its architecture is listed as not run, with the compiler it needs;
Wine's own `d3dcompiler_47` does not count, as it compiles fewer of the tests' shaders.

Run arm64 and x64 tests separately. They share `system32`. The ARM64X `d3dcompiler_47.dll` works for both, but
`dxcompiler.dll` and its validator `dxil.dll` must match the test program. With `--compilers`, each run installs
the pair it needs.

The LLVM IR Mullion generates passes the LLVM verifier before it is optimized or compiled for Metal ([CODE.md
4.1](CODE.md#4-shaders)): the converter runs the verifier itself on every module it makes. A failure that follows
unverified output is read only after the output passes. A change to cached shader output is tested without the cache,
with output reused by a second process, and with output stored by an older version rejected ([CODE.md
4.2](CODE.md#4-shaders)).

## 5. Writing a test

**5.1 State the contract.** A test opens with a comment naming the API and version, the behaviour it checks, and the
section of the specification that defines it, with a link: the [D3D11.3 functional
specification](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm) for Direct3D 10 and 11,
and the [DirectX specifications](https://microsoft.github.io/DirectX-Specs/) for Direct3D 12. Where the specification
leaves a behaviour undefined, the test says so and does not check it.

**5.2 Take expected results from the contract.** Expected values come from the specification, its reference
implementation, or a recorded observation on Windows that names the runtime and the device. They never come from what
Mullion produces.

**5.3 Choose inputs that can tell cases apart.** Inputs cover every decision the code makes, and sizes below, at and
above each internal limit: a batch, a SIMD group, a threadgroup, a page, the end of a buffer. Two quantities that are
often equal differ in at least one case. A change to lifetime also tests release, cleanup and reuse, and a change to
order uses values that show which operation came last. Generated inputs record their seed.

**5.4 Observe the result itself.** A test reads back what was written and reports each wrong value with its location.
Each location the test expects to change starts with a value it cannot be expected to hold, so a missing write cannot
pass as a correct one. A checksum alone does not do, since reordered or cancelling errors keep it. A presentation test
names the presentation path it uses and checks the pixels that path displayed.

**5.5 Register every variant.** A test is registered for each API version, shader front end, ABI and capability it
applies to, with its time limit and whether it can share the GPU with other tests: a test directory's `meson.build`
names each test once, with its extra sources and its suites, and registers it for each shader front end with its time
limit, and a test of the `timing` suite never runs beside another. `d3d12_test.hpp` has what a test is written with:
`front_end` gives the compiler of its variant, `step` names what it is doing, `expect` makes each check and `verdict`
prints its last line. Every registered variant appears when the tests are listed.

The D3D11 and D3D12 `tessellation_streamout_parts` variants run the same stream output checks with a lower draw
budget (`MULLION_MAX_MESH_THREADGROUPS=1024`). They check patch and instance numbering across splits, including a
nonzero start instance, append and overflow. Direct and indirect draws each cover a viewport. The pixels record
the final patch and instance, even when earlier patches generate more triangles. The D3D12 `tessellation_mesh_output_wide` variant draws the same
2,560 patches as the regular test in one instance instead of 40. Splitting only between instances leaves that draw
too large. A smaller budget exercises the split path on newer GPUs. Only a run on Apple7 or Apple8 can check its
driver’s limit on payload and mesh output.

## 6. Running tests and reading results

A run lists the tests and configurations it needs, runs them, and accounts for each one: `tests/run.py --build <build>
--wine <wine>` runs every test the build declares, or those whose names begin with the names given after it (`--exact`
takes whole names, where a test's name in its source also takes its runs per front end, `_dxil` and `_dxbc`, and `--suite`
a suite). An unknown test name, a missing binary or an empty selection stops the run with
an error.

A test passes when it observed the expected result, completed, and raised no unexpected Metal validation or device
error. A test of error handling declares the error it expects, and checks the outputs, the cleanup and the completion
state the API defines for it, with the test process exiting normally. Results are reported as passed, failed, skipped,
unsupported, crashed, timed out or not run because setup failed: the runner's own verdicts are passed, failed and
skipped, and what a test said last tells a crash or a test that outlived its time from wrong results. Each test's line
has the family it ran as, its verdict, its time and what it said, and the last lines count the verdicts and how many of
them the list of known failures has. The run's exit status is zero only when nothing differs from that list. A required
test that did not run leaves the run incomplete.

The runner records peak memory by test command and Metal validation setting on this Mac. Each conformance
case has a separate peak, including functions that share a command and shader files with the same basename.
A new command runs alone. An unsampled case stays isolated on later runs. A measured
test waits while others might grow into the space it needs. If its recorded peak exceeds
the memory available above the kernel's pressure threshold even by itself, the runner reports
`failed: not started` with both sizes in bytes. The conformance runner finishes the other tests and exits
unsuccessfully. With `--update`, only tests that ran get new verdicts. Free the required headroom and use
`--only suite:function` for each missing result.

The suite's own failure handling is tested too: missing inputs, unknown tests, contradictory results, interrupted
processes, stale builds, a changed failure report and a failure followed by a passing retry: `tests/host` has the tests
of the runner's own parts, its lock, its memory admission and its installer among them.

**6.1 Run under validation.** Correctness runs enable Metal's [API
validation](https://developer.apple.com/documentation/xcode/validating-your-apps-metal-api-usage).
[DEBUGGING.md](DEBUGGING.md) describes captures and other tools for reading a failure.
Tests that use `ExecuteIndirect` can hang under `--validate` on Metal 4, at 100% CPU with no error: Metal's shader
validation faults while decoding a report ([#165](https://github.com/dttdrv/mullion/issues/165)). Such a test is not
slow, and more time does not help. `MTL_DEBUG_LAYER=1` alone validates its API use.
On macOS 27.2, shader validation also zeroes a shader's program-scope constants in a pipeline that supports indirect
command buffers, so a test can fail only under validation: look for `Invalid load` at an
address it never bound. `MTL_SHADER_VALIDATION_GLOBAL_MEMORY=0` avoids it, and turns off the checks of memory loads.

**6.2 Give every skip its reason.** A skip names what is missing and where. An optional capability the configuration
lacks is a skip. Support that the API version, feature level or reported tier requires is never skipped: when it is
missing, the test fails. A capability Mullion reports and then fails to provide is a failure as well, and a support
check does not hide it.

**6.3 Measure the shader store.** On an idle Mac, run
`meson test -C build --no-rebuild -j1 --benchmark --verbose host_shader_store host_shader_store_held`
against an existing build. Each case queues 16,384 tiny records and 512 archive updates in a fresh store, checks
lookups and verifies every record and file number after the queue drains. The second keeps the writer locked
through submission and lookup. Compare the time from submission through drain as well as p50, p95, p99 and
maximum submission latency per 32 records. These host measurements exclude Wine, pipeline compilation and GPU work.

### Checking a shared draw

For a change to [`AppendDirectDraw`](ARCHITECTURE.md#following-a-draw), start with one run that reaches the
shared code through both recorders. Use an ARM64X build with all four APIs and their tests built.

```sh
tests/run.py --build build --wine "$WINE_ROOT" --clone --exact \
    d3d9_draw_contract d3d10_draw d3d11_default_updates d3d12_instances d3d12_steady
```

The [Direct3D 9 test](../tests/d3d9/d3d9_draw_contract.cpp) checks what a draw accepts and the state it leaves
behind. [Direct3D 10](../tests/d3d10/d3d10_draw.cpp) checks which vertices and instances reach the shader.
[`d3d11_default_updates`](../tests/d3d11/d3d11_default_updates.cpp) reads the pixels drawn after a buffer
changes. [`d3d12_instances`](../tests/d3d12/d3d12_instances.cpp) checks direct, bundled and indirect draws
against the expected inputs. [`d3d12_steady`](../tests/d3d12/d3d12_steady.cpp) checks frame zero against
the scene and later frames against frame zero. A stable wrong picture fails too.

For a change to pass submission, [`d3d11_profile`](../tests/d3d11/d3d11_profile.cpp) checks that two
draws reach the bridge in one render pass and reads back the result.
[`d3d12_recorded`](../tests/d3d12/d3d12_recorded.cpp) replays each recording twice and checks
pixels, dispatch results, queries and stream output. [`host_render_pass_descriptor`](../tests/host/render_pass_descriptor.cpp)
reuses a color slot after a multisample resolve and then removes the attachment. Check both the slot
and its resolve target.

For [render target clears](../tests/d3d11/d3d11_clear_coalesce.cpp), run `d3d11_clear_coalesce` on both paths.
It checks each XRGB pixel after a clear and a one-pixel draw. A linear clear of the same view can share the
draw's pass. With an sRGB draw, green can still share it, but a midtone clear needs its own pass to keep the
stored bytes. The [Windows reference](../.github/workflows/windows-reference.yml) runs the same pixel checks
with `--warp`. Only the Mullion run checks which passes were submitted.

Build the Windows DLLs and Unix bridge together after any record layout change. Exercise both a combined
address batch and draw at the end of a block and a draw that spills into the next block. Check the bound
data and pixels in both cases.

For indirect draws, run `d3d11_geometry_indirect_parts`, `d3d11_tessellation_streamout`, `d3d12_indirect_many`,
`d3d12_streamout_arguments`, `d3d12_cull_mesh` and `d3d12_pipeline_statistics`. On Direct3D 12 check both
shader formats where available. Exercise a list recorded before the argument arena grew, then replay it
after growth. With validation on, alternate ray dispatch and ordinary compute on a reused table. Check
the output and confirm that the old visible function table has been cleared. Repeat the draw checks
under memory pressure with the device residency set detached.

An input test alone can miss this path. [`d3d11_ia_draws`](../tests/d3d11/d3d11_ia_draws.cpp) checks the
values by stream output and disables rasterization on Direct3D 11. For vertex or instance starts near
`UINT_MAX`, run [`d3d11_primitiveid`](../tests/d3d11/d3d11_primitiveid.cpp) and `d3d12_instances` with
`--validate`. Both check the pixels. A draw can produce the expected pixels
and still fail Metal's range checks.

Use a [failing control](#7-failing-controls-and-repeats) to show that a wrong offset is detected. Cover the
[affected ABIs](#2-building-the-tests), [queues](#8-gpu-families) and validation runs separately. The
`ExecuteIndirect` caveat in 6.1 applies to the Direct3D 12 cases here.

## 7. Failing controls and repeats

**7.1 A control fails for the defect.** A failing control runs the same test with the same expectations on the code
without the change, or with the repaired behaviour deliberately broken in isolation. It reaches the changed operation
and gives the wrong result the defect causes. A crash or a timeout counts only when it is traced to that defect, and a
build, compiler, fixture or loader failure does not count.

Each `tests/breaks/<test>[.<n>].patch` restores one defect. Before the Mac builds, `python3 .github/check-faults.py`
checks that each fault applies separately to the staged source and leaves the other fault files alone. The Mac
test build checks that each fault selects a registered test and that its programs exist in that build.

`tests/faults.py` compares the original and changed builds. With separate library and test builds, a Windows
fault rebuilds the library. A host fault rebuilds the test build because the program contains the implementation.
For example, `host_async_present_ring` must detect a dropped frame after a drawable timeout. The runner counts a new
wrong result or the exact Metal diagnostic named after `# validate`. A bare `# validate`
enables validation on both builds and still requires a new wrong result. A skip, timeout, unexpected crash or
incomplete run gives no answer.

The [ray query fault](../tests/breaks/d3d12_rayquery.9.patch) can leave every hit intact. It names the
invalid binding Metal reports, which can repeat for each dispatch. A different diagnostic or an unrelated
failure in the same run gives no answer. The [NV12 fault](../tests/breaks/d3d12_planar.patch) names a texture
view assertion that stops the call before readback.

**7.2 Repeat what can vary.** New tests, and tests of timing, lifetime, threading or order, run several times, in fresh
processes and, where it applies, repeatedly within one process: `--repeat <n>` runs each test that many times, and with
`--jobs` a test that failed beside others runs once more alone and is listed. Every attempt is reported. A failure
followed by a passing retry is still a failure, and a run repeated alone can help find interference but does not replace
the first result. Passing a fixed number of repeats does not show that a race is absent.

## 8. GPU families

Each result names the physical GPU and the capabilities exposed during the run, with the macOS and Wine versions, the
ABI and the shader front end. The bridge answers from the GPU it runs on ([CODE.md 1.5](CODE.md#1-design)): no capability
answer is masked to another family's, so a run on a newer Mac does not reproduce an older GPU's scheduling, compiler,
memory, timing or driver behaviour, and cannot measure its performance. A change to one GPU's own behaviour is tested
on that GPU.

Fault patches use `# family native` by default. A numbered `# family 7`, `8` or `9` selects that physical
Apple GPU generation. Metal can report support for several
generations, so the fault runner checks the highest supported generation through Metal before it copies or builds
anything. A newer GPU cannot exercise a missing capability by taking the older generation's name. If no requested
generation applies, the fault gives no answer. An explicit native mode accepts the current GPU without probing.
Unknown or duplicate selections fail before a build.

## 9. Conformance, coverage and faults

`tests/mullion-test` runs the build's tests and adds conformance or coverage when given their inputs.
Use `--stage tests,conformance` to require both. The command rejects an unknown stage or a required
stage with missing inputs. A failure during the coverage run also makes the command fail.

**9.1 Known failures stay failures.** The [runner](../tests/run.py) compares ordinary runs with
[`tests/known.txt`](../tests/known.txt). With `--validate` or `--validate-shaders` it looks for
`tests/known-validated.txt`. A missing default list counts as empty, so every failure or skip is new. Use
`--known` to select another existing list.

List each known failure with its test and case, configuration, diagnostic, cause and tracking issue. Each line
has the form `<family> <test> <what it said> -- <cause>`. A failure gives the number of wrong results and a digest
of them. `--record` writes a complete run's results in this form. A changed report from a
listed test, a new failure, an unexpected pass and a missing result each show as a difference. A change that fixes a
listed failure removes it. A crash, a timeout or a test that stopped early is never a known failure, since it hides the
cases after it. The list compared against is an identified, reviewed baseline, and a change to it, or to an expected
result, needs evidence independent of the run being compared. "No new failures" and "every test passed" are reported as
different results.

**9.2 Conformance runs account for every case.** The [Wine](https://gitlab.winehq.org/wine/wine) and
[vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) Direct3D tests run against Mullion from pinned
revisions, with any patches kept and explained: `tests/conformance.py` builds Wine's tests from a Wine source tree and
its build (`--wine-source`, `--wine-build`) and vkd3d-proton's from a checkout (`--vkd3d-proton`), runs each test
function in a process of its own, and prints every verdict that differs from the one `tests/conformance` records.
`--update` records the run. The only supported family is `native`. Each upstream check keeps
its own result, a test that ran only partly is reported as partial, and an absent or empty suite fails the run.
Wine splits Direct3D 9 across several files. Include the entry point when selecting a function, for example
`--only wine-d3d9:device/test_reset` or `--only wine-d3d9:d3d9ex/test_reset`. They exercise different devices.

**9.3 Coverage and fault scores are measurements, not proof.** Coverage states what was counted and what it was counted
against. A deliberate fault needs a [failing control](#7-failing-controls-and-repeats). Faults that survive, do
not build or give no answer are reported as such: `tests/faults.py <test or patch>` prints for each fault that it was
caught, was not caught or does not build.

**9.4 Fuzzing the converter.** `tests/fuzz.py --build build --wine <Wine with the build's libraries>` writes random
integer programs as compute shaders, runs them through Mullion (`tests/d3d11/d3d11_shader_fuzz.cpp` runs a batch in one
process) and compares every word with an exact reference of Direct3D's rules, and with three forms of each program that
must agree with it: its inputs through `^ zero`, its body in a function, and in a loop that runs once. There is no WARP
on a Mac to compare with, so the reference and the forms are the oracles; a form that alone differs points at the
construct it adds. Microsoft's compiler folds some expressions by rules of its own, so the generator keeps those out
(the script's comment says which). A wrong program is kept in `--out` with its inputs and the words it wrote, and
`MULLION_FUZZ_DISASSEMBLE=1` puts its DXBC beside it for `build/src/airconv/darwin/airconv -S`. 3,000 programs take
about a minute; what it found is in [workarounds.md](workarounds.md#in-the-shader-converter).

**9.5 Other translation layers.** `tests/lanes.py --lane mullion=<Wine> --lane dxvk=<Wine>:<DXVK's DLLs> d3d11_` runs
the build's tests through each lane, the lane's DLLs beside a copy of each test's program, and lists first the tests
Mullion alone fails. On the M6 (macOS 27.3) every D3D10 and D3D11 test Mullion fails, DXVK-MacOS fails with the same
count of wrong results (`d3d11_fullscreen` aside), which puts those failures in the Apple GPU, the tests' expectations
or what both share, not Mullion's D3D11. That DXVK reaches Metal through `winemetal.dll` as Mullion does, so a fault
of the bridge would show in both; D3D12 needs a lane of its own (VKD3D-Proton, D3DMetal).

**9.6 Historical D3DMetal comparisons.** The comparison in `tests/compare` required an x86_64 macOS executable
for D3DMetal's calling convention. The ARM64X build does not produce that executable. Keep those results separate
from measurements on ARM64 Wine.

## 10. Performance

Start with the work the change removes ([CODE.md 5.1](CODE.md#5-performance)) and the time the player waits for.
A faster draw call can leave a frame unchanged. For example, reducing a frame from 10 ms to 9 ms gives a
speedup of 10 / 9 or about 1.11×. A tenfold speedup of that frame would have to save 9 ms. Work that
overlaps the GPU may save less elapsed time than it saves CPU time.

**Measure the same work.** Compare release builds from the same source with and without the change. Verify the
loaded DLLs and native bridge. Match the Wine build, emulator settings, Mac, power source, resolution, frame
limit, upscaling and frame generation. Keep other GPU jobs and builds out of timed runs. Alternate builds and
start each repetition in a fresh process. Separate cold launches, shader compilation and steady play.

**Check the output first.** Match the scene and camera route, shader compilers, cache state and warm-up.
Check the draw counts or scene markers at both ends, read back the result and inspect errors in the log.
For flicker, check consecutive frames, including a change in the expected picture. For a claim about what the
player sees, capture the [actual window](../CONTRIBUTING.md#1-reporting-a-problem). A
[Metal capture](DEBUGGING.md#5-capture-a-metal-frame) shows the commands and resources. Run validation and
[profiling](DEBUGGING.md#7-read-a-hang-or-a-slow-frame) separately. On Direct3D 12, `MULLION_DIAG=profile`,
GPU record checks and encoder tracing each disable parallel encoding in the
[queue](../src/d3d12/d3d12_command_queue.cpp).

**Time the complete run.** For a fixed number of frames, finish the warm-up before starting the clock.
Keep the usual number of frames in flight and time through completion of the last frame. Adding a wait after
every frame serializes a pipeline that would otherwise overlap frames. Divide the baseline elapsed time by
the changed build's elapsed time for the same work. Keep CPU recording time, process CPU time, GPU time and
elapsed time separate. They can overlap. A fence confirms completion of work on a queue. Use presentation
timestamps for the times frames reached the screen.

In `d3d12_metal4_passes`, 4,097 consecutive timestamps between two draws require exactly two render passes.
The first ends before the second draw. All the intervening queries can use the same end sample, even across a
counter heap boundary. A single pass can include the second draw in the first measurement. The
[timestamp reproducer from #846](https://github.com/athei/mullion/commit/77537370b670b9c9ea405d2226d8b811e234cf44)
checks the intervals themselves.

`tests/run.py --benchmark` runs the registered benchmarks. `tests/perf/perf_probe.py run` measures individual
scenes and `compare` reads the saved results. Keep each launch's output, the median and range, the slowest
stretch and the reason for any exclusion. Compare repeated runs of the unchanged build first. A difference
within that spread is inconclusive. Report a result for the workload measured. For a shared change, include
the other callers and a scene that leaves the changed path idle.

Use one probe executable for both builds. With a matching Wine installation and prefix, run this once per build
and alternate the order for the next pair. For Direct3D 9 or 11, substitute that API's probe and scenes.

```sh
tests/perf/perf_probe.py run --build "$build" --wine "$wine" --prefix "$prefix" \
    --exe "$probe" --scenes draws,draw_bindings --frames 300 --warmup 60 --label "$name" --out "$name.json"
tests/perf/perf_probe.py compare before1.json after1.json before2.json after2.json --max-regression 10
```

`--repeat` requests a fresh process for each repetition. A scene refused for lack of memory keeps the
refusal in the report and fails the run. Each shader salt shares the same scene's memory budget.
The summary uses the median of each metric across launches.
`--keep best` shows the launch with the shortest median frame interval. Both save every launch. The comparison
always uses all launches and shows their ranges. An optional limit, 10% above, fails on an increase beyond it in
any median, p95 or completed time. Choose it from repeated measurements of the unchanged build. A threshold cannot establish
a speedup. Older files without individual launches can be displayed but cannot enforce a limit.

On all three APIs, `completed_ms` is the elapsed time for the whole measured block. It starts after warm-up work finishes
and ends when the queue completes the last measured frame. This excludes pixel checks, timestamp readback and the
serialized pass. It does not measure when a monitor displays the result. Probes without this line remain readable
and can only be compared to one another.

On Direct3D 12, `cpu` is the frame interval including presentation. `work` ends at the queue signal and `api` also
excludes the initial wait for a free frame slot. Both include waits inside the scene. `gputs` measures the main
list on the GPU. In `many_lists`, the main list starts the frame and resumes after the last of the 40 submissions,
so this includes all 1,000 draws. The worker lists submitted before the main list in `mt_submit` fall outside that interval.
`gpu` is elapsed time from the final submission to fence completion in a separate pass of 60 serialized frames.
On Direct3D 9, use `tests/perf/d3d9_perf_probe.exe`. The `dynamic` and `managed` scenes alternate 96 small mesh
edits with draws from application memory. The matching `_grouped` scenes do the same work with the draws first.
The `_in_use` scenes rewrite a marker slot between draws that read it. `dynamic_ranges` and `system_ranges`
write each marker to its own slot in a bound buffer. The matching `_append` scenes use `D3DLOCK_NOOVERWRITE`
after the first ordinary write of each frame. Compare each pair to catch whole-buffer copies on disjoint writes.
The `sprites` scene clips and textures 4,096 sprites, alternating opaque and translucent draws. In `sprites_steady`
every sprite is translucent.

The Direct3D 9 probe waits for each frame's event, including warmup. The `api` interval ends with the event
submission. The `frame` interval includes the wait and `gpu` comes from timestamp queries. The `completed_ms`
interval covers the measured frames through the last event. Readback follows the last event. Each target adds
16 KiB of pixel data and the probe checks all 4,096 pixels in every measured frame.

On Direct3D 11, `frame` includes waiting for a free slot with three frames in flight. `gpu` comes from
timestamps. Scenes with a pixel check read the last measured image after the final event.

Scenes marked `[grid]` in the Direct3D 12 probe's `list` check a pixel in every distinct grid cell drawn in the last
timed frame, outside the measurement. The textured grids check sampled RGB and alpha. In `rt_rebind` this includes
the blend over all warm-up and timed frames. Check `checked_pixels` before using a result. A tiny scissor can disable
the check for textured draws. Unsupported hardware features return 77. A failed launch, missing samples or an error
in the log invalidates the run. Neither an unsupported scene nor a failed run can enter a comparison.

## 11. What a pull request reports

A pull request reports the evidence [CONTRIBUTING.md 3](../CONTRIBUTING.md#3-showing-that-it-works) asks for, as the
runner printed it: the command, the line of every test that did not pass, and the counts the run ended with.
