# Workarounds for Apple's Metal stack

Mullion works around some faults in macOS's Metal driver and shader compiler. Each workaround has a name, applies
only where its fault was seen, and can be turned off to check whether a macOS release or GPU still needs it:

```
MULLION_DISABLE_WORKAROUNDS=memory_limit wine game.exe     # one, or several separated by commas
MULLION_DISABLE_WORKAROUNDS=all wine game.exe              # every one
```

The first time a workaround changes what happens, the log says so once with a warning; `MULLION_TRACE_API=heavy`
logs every time. The registry is [`mullion_workarounds.hpp`](../src/mullion/mullion_workarounds.hpp): a new workaround
adds its name there, its row below, and a test that fails without it.

| Name | Fault | Where | What Mullion does |
|---|---|---|---|
| `memory_limit` | Allocating more than `recommendedMaxWorkingSetSize` and making it resident panics the kernel ([KosmicKrisp's KK_WORKAROUND_20](https://docs.mesa3d.org/drivers/kosmickrisp/workarounds.html), fixed in macOS 27) | macOS 26 and earlier | Refuses an application's buffer, texture, committed resource or heap that would take the device's allocated memory past 95% of the working set, with `E_OUTOFMEMORY` ([`mullion_memory.hpp`](../src/mullion/mullion_memory.hpp)). The budget DXGI reports is that 95% on every macOS |
| `resolve_samples` | A pass that loads an 8-sample attachment, draws and resolves at the end can corrupt a 4x4 block. An [upstream](../README.md#credits) Direct3D 11 reproducer saw 111 wrong frames in 55,640 with the resolve in the draw pass and none in 82,970 with a separate resolve pass | M5 Max, macOS 27.3.1; not at 2 or 4 samples, and not in a pass that loads nothing | A resolve of 8 samples, by `ResolveSubresource`, `ResolveSubresourceRegion` or `EndRenderPass`, gets a pass of its own if the pass before it loaded an attachment ([`d3d12_resolve_samples`](../tests/d3d12/d3d12_resolve_samples.cpp)) |

## In the shader converter

The converter's workarounds are always on. [`tests/fuzz.py`](../tests/fuzz.py) found these, and
[`tools/metal-bench/integer_miscompiles.swift`](../tools/metal-bench/integer_miscompiles.swift) shows each in plain
Metal, so a macOS release can be checked for it without Mullion.

| Name | Fault | Where | What the converter does |
|---|---|---|---|
| `sign-bit-counts` | Metal's compiler counts the leading zeros and the ones of a value it can tell is all ones or zero (a sign-extended bool) as if it were 16 bits wide: `clz(c == 0 ? ~0u : 0u)` is 16, `popcount` of it 16 | M6, macOS 27.3 | Every 32-bit `clz` is a `ctz` of the reversed bits, and every 32-bit `popcount` a `popcount` of them, which Metal does not fold back ([`airconv_context.cpp`](../src/airconv/airconv_context.cpp)) |
| `constant-dividends` | Metal's compiler divides a constant by a variable wrongly for some divisors, how many depending on the program around it: `0xfffffffe / 3` gives `0x55555555`, and over a million divisors `0xfffffffe / y` was wrong for 12% in one kernel (a division of two variables is right) | M6, macOS 27.3 | A 32-bit constant dividend goes through `reverse_bits` twice, which Metal does not fold, so the division is of two values |
| `sample-status` | Metal's compiler miscompiles an AIR sample whose `i8` status result is unused: a pipeline that emulates the minimum and maximum filters and asks for indirect command buffers can be refused with AGXMetal Code=3 "Fragment shader cannot be used with indirect command buffers", and one without them reads zero from the texture | Apple9, macOS 26.5 | The converter keeps the first unused sample status live with one volatile store per shader function ([`air_builder.cpp`](../src/airconv/nt/air_builder.cpp)); the stored value has no semantic effect ([`d3d12_sample_status.cpp`](../tests/d3d12/d3d12_sample_status.cpp), `tests/breaks/d3d12_sample_status.patch`) |
| `minmax-border` | Metal's compiler takes the magnification filter for a minified read of a one-mip texture when a shader has the minimum and maximum filter emulation and no custom border branch | Apple9, macOS 26.5 | A pipeline whose custom border emulation is left out keeps the branch where the minimum and maximum filter emulation is in the shader ([`dxbc_converter_base.cpp`](../src/airconv/nt/dxbc_converter_base.cpp); [`d3d12_sample_filter.cpp`](../tests/d3d12/d3d12_sample_filter.cpp), `tests/breaks/d3d12_sample_filter.patch`) |

Not worked around: the same 16-bit view of a sign-extended bool also reaches `min` and `max` of two such values and a
third (`min(min(v1, v2), a)` is `0xffff`). Doing so would cost every integer `min` and `max` an operation, and the
values only come from comparisons a shader stores as integers; `tests/fuzz.py` still finds it in about one program in
a thousand.

The converter itself made DXBC's `udiv` with an LLVM division by a divisor that may be zero, which LLVM takes as a
promise it is not, and dropped the all-ones a division by zero gives where a `firstbithigh` read the remainder. That
was Mullion's fault, not Metal's: it divides by one where the divisor is zero, as its DXIL path did already.

## Faults other drivers report, not yet seen in Mullion

LunarG's KosmicKrisp (Vulkan on Metal 4) keeps a dated list of faults in
[its documentation](https://docs.mesa3d.org/drivers/kosmickrisp/workarounds.html). Mullion emits Metal IR (AIR)
rather than Metal Shading Language, so faults in the MSL front end do not reach it, but faults in the back-end
compiler and the hardware can. These have no Mullion workaround yet; each needs a test that shows whether it
reaches Mullion's output before one is added:

| KosmicKrisp | Fault | Where |
|---|---|---|
| KK_WORKAROUND_6 | Device memory written and read again by one thread is not coherent unless the pointer is marked coherent | macOS 26 (fixed in 27) |
| KK_WORKAROUND_13 | Metal 4's out-of-bounds guarantee for index buffers fails for 16-bit indices not 32-bit aligned (FB23291220) | macOS 26.5, 27 betas |
| KK_WORKAROUND_14 | `NaN * 0.0` folds to `0.0` under relaxed math | macOS 26.5, 27 betas |
| KK_WORKAROUND_16 | An out-of-range LOD clamps instead of reading zero | M5, macOS 27 |
| KK_WORKAROUND_18 | Stale reads after a barrier | macOS 26 (fixed in 27) |
| KK_WORKAROUND_19 | Spills to threadgroup memory read zero under `dispatchThreadsWithIndirectBuffer:` (FB25516856) | M1, M2 |

Apple's compiler aborting on a device-coherent texture access in Metal 4's AIR on the M5 Ultra
(`src/airconv/dxbc_converter.cpp`, the comment on globally coherent textures) and several `MTL4Compiler` objects used
at once corrupting the heap on macOS 26 (`device_compiler` in `src/winemetal/unix/metal_device.c`,
`KK_WORKAROUND_11`, FB22683138) are faults of this kind that Mullion already avoids.
