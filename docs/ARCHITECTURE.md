# Architecture

This document is a map of Mullion's code for someone about to change it: where each part lives, what it owns, what
crosses each boundary, and the invariants each layer keeps. How a change is prepared is in
[CONTRIBUTING.md](../CONTRIBUTING.md), the rules for the code are in [CODE.md](CODE.md), how a change is tested is in
[TESTING.md](TESTING.md), and how a failure is investigated is in [DEBUGGING.md](DEBUGGING.md).

## 1. The overall shape

Mullion is a set of Windows DLLs that a game loads through Wine in place of Direct3D, and a native macOS library
that talks to Metal. Each API records work in its own form before the GPU runs it:

```
Direct3D 9 call --+
Direct3D 10 call -+
                  v
Direct3D 11 call -> captured operation -> encoding thread --+
                                                            +-> bridge command records -> Metal command buffer
Direct3D 12 call -> bridge command records in the allocator +
                                    ^
shader bytecode (DXBC or DXIL) -> airconv -> Metal library
```

A Direct3D 11 draw passes through these steps, and the thread that runs each one matters as much as the code:

| Step | Where it runs | Code |
|---|---|---|
| 1. The game sets state and calls `Draw`. The context compares the state with what it last recorded and appends an operation to the current chunk. | the game's thread | [`d3d11_context_impl.cpp`](../src/d3d11/d3d11_context_impl.cpp) |
| 2. A flush, a present or a wait for the GPU hands the chunk over. | the game's thread | [`d3d11_context_imm.cpp`](../src/d3d11/d3d11_context_imm.cpp) |
| 3. The operations run and become render, compute and copy passes, which are merged where the order allows it. | the encoding thread | [`mullion_context.cpp`](../src/mullion/mullion_context.cpp) |
| 4. Each pass crosses the bridge as one list of commands and is encoded with Metal. | the encoding thread | [`winemetal_unix.c`](../src/winemetal/unix/winemetal_unix.c) |
| 5. The command buffer completes, and the chunk's memory and objects are released. | the completion thread | [`mullion_command_queue.cpp`](../src/mullion/mullion_command_queue.cpp) |

The game's thread is usually the one that limits the frame rate, so work moves from the first two steps to the later
ones where it can.

Direct3D 11 and Direct3D 12 record and submit work in two separate ways
([section 2](#2-recording-submission-and-completion)). They share resources, shader conversion, the bridge to Metal
and presentation. Direct3D 9 and 10 are implemented on Direct3D 11. Direct3D 10 is a thin layer
([`d3d10_device.cpp`](../src/d3d10/d3d10_device.cpp)), and its device is created through Direct3D 11
([`d3d10core.cpp`](../src/d3d10/d3d10core.cpp)). Direct3D 9 differs more and has
[a section of its own](#9-direct3d-9).

| Directory | Owns |
|---|---|
| [`src/dxgi`](../src/dxgi) | adapters, outputs, factories and swap chain creation |
| [`src/d3d11`](../src/d3d11), [`src/d3d10`](../src/d3d10) | the Direct3D 11 and 10 interfaces, their contexts and D3D11On12 |
| [`src/d3d9`](../src/d3d9) | Direct3D 9 on Direct3D 11: its device, state, fixed function and shader translator |
| [`src/d3d12`](../src/d3d12) | the Direct3D 12 device, command lists, queues, descriptors, pipelines and resources |
| [`src/mullion`](../src/mullion) | what the APIs share: the device, the command encoding under Direct3D 9 to 11, buffers and textures, presentation, the shader cache |
| [`src/airconv`](../src/airconv) | shader conversion from DXBC and DXIL to Metal IR |
| [`src/winemetal`](../src/winemetal) | the bridge: Metal objects on the Windows side, and their native implementation in [`unix/`](../src/winemetal/unix) |

Each device finds the Metal device through DXGI's adapter: Direct3D 11 through the shared Mullion device in
[`mullion_device.cpp`](../src/mullion/mullion_device.cpp), Direct3D 12 through a device of its own in
[`d3d12_device.cpp`](../src/d3d12/d3d12_device.cpp).

D3D11On12 joins the two paths. It creates a Direct3D 11 device with its own queue, shares resources with the
Direct3D 12 device, and orders the two queues through fences and shared events
([`d3d11_on12.cpp`](../src/d3d11/d3d11_on12.cpp)).

**Processes.** The native library is always arm64. An ARM64 game calls it through the ARM64 half of the ARM64X DLLs and
an x64 game through the ARM64EC half, so an emulator such as FEX translates the game's own code and Mullion's runs
natively. A 32-bit game loads separate i386 DLLs, which the emulator translates along with the game, and which call
the same native library. Work on the game's thread therefore costs a 32-bit game more than it costs an x64 one, and
work done past the bridge costs the same for all three.

## 2. Recording, submission and completion

Recording, submission to Metal, completion on the GPU and the moment the CPU can see the result are four separate
events, and a change keeps them apart.

**Direct3D 11.** A context call validates the state it needs and records an operation, which captures that state
([`d3d11_context_impl.cpp`](../src/d3d11/d3d11_context_impl.cpp)). Draws with geometry shaders or tessellation choose
their own paths here. The immediate context appends operations to its current command chunk
([`d3d11_context_imm.cpp`](../src/d3d11/d3d11_context_imm.cpp)). A deferred context records the same operations into a
command list that the immediate context later executes ([`d3d11_context_def.cpp`](../src/d3d11/d3d11_context_def.cpp)).

The queue's encoding thread runs a chunk's operations against `ArgumentEncodingContext`, which encodes them into a
command buffer that the queue then commits ([`mullion_context.cpp`](../src/mullion/mullion_context.cpp),
[`mullion_command_queue.cpp`](../src/mullion/mullion_command_queue.cpp)). A second thread waits for each command buffer
to complete, performs the readbacks and callbacks the chunk asked for, resets the chunk, and advances the coherent
sequence number from which buffer allocations are reused.

**Finding the render passes.** An Apple GPU draws in tile memory, and each pass boundary can cost a store to main memory
and a load back. Direct3D 11 has no passes, so Mullion finds them. While a chunk's operations run, the context keeps a
list of what each Metal encoder would hold. At the flush, `checkEncoderRelation` compares neighbours and joins what it
can: a clear becomes the load action of the pass that draws next, a resolve the store action of the pass that drew, and
two passes on the same targets become one ([`mullion_context.cpp`](../src/mullion/mullion_context.cpp)). A target is not
stored when a clear or a discard follows and a single encoder has used it since its last write. If several have, the
store stays, because an earlier reader may still move into a later pass.

**Order between encoders.** Metal does not track hazards for most of these resources. A tracker for each buffer slice
and texture subresource remembers the last encoder that wrote and those that have read since
([`mullion_deptrack.hpp`](../src/mullion/mullion_deptrack.hpp)). An access that depends on another encoder waits for its
fence, and one that depends on its own encoder adds a barrier. The same record decides which passes may be joined, so an
access that bypasses the tracker is a bug even when the picture looks right. Within a render pass a barrier orders
pixels only in the same tile, so a Direct3D 11 draw whose pixel shader loads what an earlier draw stored starts a new
pass.

**What a command keeps alive.** A command runs later on the encoding thread, so what it points at has to live until then.
A reference count per command would make two threads write the same number at every draw, so one reference serves many
commands: a vertex or constant buffer is held once a pass, and the memory behind a dynamic buffer once a chunk. Sampler,
depth stencil and rasterizer states need none, because the device keeps each one until its queue has stopped. A change
that replaces an object behind such a pointer records a new reference first.

**Direct3D 12.** A command list records its commands into memory its allocator owns, and `Close` ends the list
([`d3d12_command_list.cpp`](../src/d3d12/d3d12_command_list.cpp),
[`d3d12_command_allocator.hpp`](../src/d3d12/d3d12_command_allocator.hpp)). A bundle keeps its calls and replays them
against the state of the list that executes it.

`ExecuteCommandLists` takes what the lists recorded, keeps their allocators alive, and hands the encoding to the queue's
own thread, so that the application's thread goes on recording
([`d3d12_command_queue.cpp`](../src/d3d12/d3d12_command_queue.cpp)). That thread creates Metal encoders, applies the
barriers, and passes the recorded commands to the bridge. A queue that waits on a fence holds its later work back until
the fence is signalled. Destroying the queue can cancel held work instead: its allocators are then released without the
completion callbacks, and that work never retires. Another thread waits for completion, resolves results the CPU reads,
releases the allocators, and signals the fences that follow.

Waiting for its lists before an allocator is reset is the application's duty, as
[`ID3D12CommandAllocator::Reset`][allocator-reset] specifies. An allocator reset earlier logs an error and leaves what
its lists recorded to the queues, which keep it until the work they were given has completed.

[allocator-reset]: https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset

**Threads.** Direct3D 11's queue owns an encoding thread, a completion thread and a thread that listens for shared
events. Direct3D 12's queue owns a thread for held work, a completion thread and a watchdog that reports command
buffers awaited too long. Direct3D 11 compiles shader variants on worker threads, while Direct3D 12 compiles in the
thread that creates the pipeline ([section 5](#5-shader-conversion-and-caches)). The bridge attaches a layer to a
window on the main queue, and drawing a frame through GDI runs after the GPU completes it
([section 7](#7-presentation)). [DEBUGGING.md](DEBUGGING.md) describes how to read these threads in a hang.

## 3. Resources and memory

A resource, its current allocation, its views, its GPU address and its residency are five different things.

A Direct3D 11 buffer can replace its allocation and keep its identity, and a dynamic buffer reuses old allocations
once the GPU has passed them, by the coherent sequence number
([`mullion_buffer.cpp`](../src/mullion/mullion_buffer.cpp),
[`mullion_dynamic.cpp`](../src/mullion/mullion_dynamic.cpp)). Replacing an allocation is itself recorded, in order
with the other operations. An operation resolves the buffer's current allocation when it is encoded, after the
replacements recorded before it, and the chunk keeps that allocation alive until the GPU has completed it
([`mullion_context.hpp`](../src/mullion/mullion_context.hpp)).

A full clear of a depth buffer also takes a new allocation, but only if something read the old one since it was drawn, as
with a shadow map that is sampled and then drawn again. Otherwise it is cleared in place, which costs no memory and lets
the pass before it skip its store.

Direct3D 12 creates committed, placed and reserved resources ([`d3d12_device.cpp`](../src/d3d12/d3d12_device.cpp)).
A placed resource is checked against its heap's bounds and alignment, and a reserved resource needs Metal's
placement sparse support, which sets the tiled resources tier. A buffer registers its GPU address and residency
when it is created and removes them when it is destroyed ([`d3d12_buffer.cpp`](../src/d3d12/d3d12_buffer.cpp)).
Whether it can be mapped depends on its heap's CPU access, not on the Mac's shared memory.

Residency changes collect at the device and are committed before each command buffer is submitted, held ones
included. Direct3D 11 has one residency set for the process, which holds its untracked allocations
([`mullion_heartbeat.hpp`](../src/mullion/mullion_heartbeat.hpp)). A command buffer uses it while the allocated memory
is within the budget. Past that, and for an allocation not in the set, each encoder names the resources it uses.
Sparse mappings run on a separate Metal 4 queue, ordered explicitly against the work around them.

## 4. Descriptors and root arguments

This boundary connects the API's state, the CPU's encoding, GPU memory and the loads the converted shaders make.

A descriptor heap holds a CPU description of each descriptor. Shader-visible resource and sampler heaps also have
the GPU storage that shaders read, and render target and depth stencil heaps hold only CPU descriptions. In that
storage, a raw or structured buffer view carries its address, its metadata and its counter's address, and a
constant buffer view its address and size ([`d3d12_descriptor_heap.hpp`](../src/d3d12/d3d12_descriptor_heap.hpp),
[`d3d12_descriptor_heap.cpp`](../src/d3d12/d3d12_descriptor_heap.cpp)). A root signature decides the offset of each
root argument, how static samplers are stored, and the slots for heaps that shaders index directly
([`d3d12_root_signature.cpp`](../src/d3d12/d3d12_root_signature.cpp)). Recording fills those slots and copies the
argument table into memory the allocator owns.

The converter builds the shader side of the same layout on its own
([`dxbc_binding_rootsig.cpp`](../src/airconv/dxbc_binding_rootsig.cpp)). Both sides agree on layout, units, offsets,
metadata and how addresses are read, so a change to one is followed to the other. Direct3D 11 binds by slot instead,
and conversion chooses between the two layouts ([`dxbc_converter.cpp`](../src/airconv/dxbc_converter.cpp)).

## 5. Shader conversion and caches

[`airconv_public.h`](../src/airconv/airconv_public.h) is the converter's interface. `SM50Initialize` reads a DirectX
container, takes its DXBC tokens or its DXIL part, and produces the shader's state and reflection: the `SM50` and
`dxbc` names are historical and cover both formats. DXBC is decoded into control flow from its tokens. DXIL keeps its
LLVM bitcode, whose resources and operations are read, and its body is joined to the stage around it
([`dxil_converter.cpp`](../src/airconv/dxil_converter.cpp)). Both become an LLVM module for Metal's AIR target, which
is verified, optimized and written as a Metal library ([`airconv_context.cpp`](../src/airconv/airconv_context.cpp)).

What crosses this boundary is the bytecode, the reflection and the compilation arguments together. Geometry,
tessellation, mesh and ray tracing stages each have their own entry points, since Metal runs them differently.

**Geometry shaders.** Metal has none, so the vertex shader runs in Metal's object stage and the geometry shader in its mesh
stage ([`dxbc_converter_gs.cpp`](../src/airconv/dxbc_converter_gs.cpp)). The same path serves stream output, topologies
with adjacency, and primitives that have to be culled or reshaped one by one. An object threadgroup takes a fixed run of
the draw's vertices, a warp: up to 32 whole primitives of a list, or 32 vertices of a strip. `SM50GeometryWarp` decides
its size for the converter, the pipelines and the draws alike, because the payload between the two stages holds exactly
one warp.

**Tessellation.** The object stage runs the vertex and hull shaders for a batch of patches and counts the parts each patch
is drawn in. The mesh stage computes a part's points, runs the domain shader once for each vertex and joins the triangles
([`dxbc_converter_ts.cpp`](../src/airconv/dxbc_converter_ts.cpp),
[`air_tessellation.metal`](../src/airconv/shaders/air_tessellation.metal)). The tessellator uses the fixed-point
arithmetic of Direct3D's reference tessellator, so points on a shared edge match exactly. A mesh threadgroup finds each
vertex and triangle of its part by number, from the patch's factors and tables made once for the device, so its 32
threads share the work evenly and a small patch is one part. With a geometry shader, stream output, conservative
rasterization or very large vertices, the object stage writes out runs of edges, the workloads, instead.

**Floating point.** Games often draw the same geometry twice with two shaders, first for depth and then for color, and
expect the same depth from both. Before the rasterizer, whatever the position and the clip and cull distances depend on
is therefore computed exactly as written, and `ContractOutsidePosition`
([`airconv_context.cpp`](../src/airconv/airconv_context.cpp)) frees the rest. Pixel and compute shaders may be reordered,
except for what they mark `precise`. A DXBC `mad` there becomes Metal's fused operation, and a separate `mul` and `add`
stay separate.

Converted shaders are cached by each API, and in a persistent cache both share:

- Direct3D 11 keeps the variants of each shader and compiles them through its task scheduler
  ([`d3d11_pipeline_cache.cpp`](../src/d3d11/d3d11_pipeline_cache.cpp)).
- Direct3D 12 keys each compilation on the shader, the converter's version, the device and the arguments
  ([`d3d12_pipeline_graphics.cpp`](../src/d3d12/d3d12_pipeline_graphics.cpp)). When the persistent cache is
  available, threads that miss on the same key wait for one another, and the cache is checked again before
  conversion. With it disabled, each miss converts.
- Both share a persistent cache in SQLite on the native side, versioned by `AIRCONV_VERSION`
  ([`mullion_shader_cache.cpp`](../src/mullion/mullion_shader_cache.cpp),
  [`cache.c`](../src/winemetal/unix/cache.c)). Its lookups run on connections of their own, and its writes are
  queued and applied in order on a thread that converts nothing.
- The persistent cache also holds each shader's reflection, under the shader's SHA-1. A pipeline reads it from there,
  and a shader's state is made (`SM50Initialize`) when one of its functions is first converted, so a pipeline whose
  functions are stored is made without its bytecode being parsed.

Metal compiles the library once more for the GPU at hand, so the converter's own passes do only what Metal's compiler
cannot know or is kept from doing. A general LLVM pass is added only when Metal's machine code gets better from it.

[CODE.md 4](CODE.md#4-shaders) gives the rules for changing converted output and cache keys.

## 6. The bridge

A call from the Windows side to Metal goes through four steps: a method of a `WMT` wrapper
([`Metal.hpp`](../src/winemetal/Metal.hpp)), a C thunk that fills a parameter structure
([`winemetal_thunks.c`](../src/winemetal/winemetal_thunks.c)), Wine's unix call, and the native function that calls
Metal's Objective-C API ([`winemetal_unix.c`](../src/winemetal/unix/winemetal_unix.c)). Encoding passes an encoder
and a linked list of command records (`wmtcmd_base` in [`winemetal.h`](../src/winemetal/winemetal.h)), which the
native side walks.

The bridge keeps three contracts:

- **Representation.** Handles, pointers, parameter layouts and call indices are the same on both sides.
- **Ownership.** `WMT::Reference` either retains a handle it is given or takes over one a call returned already
  retained.
- **Conversion.** Structures that hold pointers are converted for 32-bit callers, nested ones included
  ([`airconv_thunks.h`](../src/winemetal/airconv_thunks.h)). Matching structure sizes do not show that a pointer,
  the lifetime of what it points to, or a result crossed correctly.

When Mullion is not cross-compiled, [`src/nativemetal`](../src/nativemetal) builds the same native sources into a
macOS build without Wine.

## 7. Presentation

A swap chain is created through DXGI ([`dxgi_factory.cpp`](../src/dxgi/dxgi_factory.cpp)), with one for each API
([`d3d11_swapchain.cpp`](../src/d3d11/d3d11_swapchain.cpp), [`d3d12_swapchain.cpp`](../src/d3d12/d3d12_swapchain.cpp)),
and both present through the shared presenter ([`mullion_presenter.cpp`](../src/mullion/mullion_presenter.cpp)). The
presenter scales and applies gamma, so presentation has visible behaviour of its own.

A window presents through a Metal layer or through GDI. The layer comes from Wine's exported Metal view functions,
or from a `CAMetalLayer` the bridge attaches to Wine's window when those functions are missing. Attaching a layer runs
on the main queue without waiting for it, since a synchronous wait there can deadlock with the thread that asked. A
window without a layer gets its frames through GDI: each frame is copied to a buffer and drawn into the window once
the GPU has completed it.

## 8. Capabilities

What Mullion reports is decided in four steps, which a change follows in order:

1. **What the device provides.** The bridge asks Metal for GPU families, sample counts, filtering and sparse
   placement, and reports what it answers: no answer is masked to another family's.
2. **What Mullion derives.** Shared code derives the Metal language version and the format support
   ([`mullion_info.cpp`](../src/mullion/mullion_info.cpp), [`mullion_format.cpp`](../src/mullion/mullion_format.cpp)).
3. **What the API reports.** Each API answers its own feature queries. Direct3D 11 selects its feature level in
   [`d3d11.cpp`](../src/d3d11/d3d11.cpp) and fills its option reports in
   [`d3d11_inspection.cpp`](../src/d3d11/d3d11_inspection.cpp). Direct3D 12 answers in
   [`d3d12_device.cpp`](../src/d3d12/d3d12_device.cpp). Its feature level counts three
   [emulated features](COMPATIBILITY.md#emulated-features) even when a game querying each one sees it as unsupported.
4. **What creation accepts, and which path runs.** Resource and pipeline creation check the same capabilities, and
   choose between native and emulated paths.

A GPU family, a Metal language version, a Direct3D feature level and a single feature's support are four separate
things, and a change keeps them apart. [CODE.md 2.2](CODE.md#2-the-direct3d-contract) gives the rule they serve: a
capability is reported only when everything it promises works.

### Metal 3 and Metal 4

The [native bridge's deployment target](../meson.build) sets the oldest macOS version it can load on. The
[Wine build](../README.md#requirements) and the [features the game requests](COMPATIBILITY.md) have their own limits.

On macOS 26 and later, [Apple's GPU table](https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf) lists
Metal 4 on M1 (Apple7), M2 (Apple8) and later families. For Direct3D 12, [`UsesMetal4`](../src/d3d12/d3d12_device.hpp)
also requires Apple9 or later, starting with M3. On M1 and M2 a Metal 4 acceleration structure build could
[complete and still miss every ray](https://github.com/dttdrv/mullion/commit/436167f7a2d4a7d319aecacdd78f2bd210276b1e).
Mullion selects the Metal 3 [command queue](../src/d3d12/d3d12_command_queue.cpp) on those chips even for games
that never trace a ray.

`MULLION_D3D12_METAL4=0` selects the Metal 3 queue for comparison. On a newer GPU this changes how commands are
encoded. It leaves the hardware's supported sample counts, texture layouts and ray tracing capabilities intact.

### MetalFX

The [NGX implementation](../src/nvngx/nvngx_d3d12.cpp) translates game requests to MetalFX. The [command list](../src/d3d12/d3d12_command_list.cpp) records inputs, sizes and history resets. The [native bridge](../src/winemetal/unix/winemetal_unix.c) creates and encodes the MetalFX objects.

| Game request | MetalFX operation | Conditions to check |
|---|---|---|
| Super Resolution | Temporal upscaling | Device support, input and output sizes, motion vectors and depth. |
| Ray Reconstruction | Denoised temporal upscaling | The game supplies `nvngx_dlssd.dll`. The bridge queries denoised scaler support for the selected queue on macOS 26 or later. |
| Frame Generation | Frame interpolation | The game supplies `nvngx_dlssg.dll`. Mullion currently uses macOS 27's [internally managed previous frame](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatordescriptor/requiresprevcolortexture). |

The [MetalFX test](../tests/d3d12/d3d12_metalfx.cpp) changes input sizes and checks frame history. For a history error, compare consecutive outputs across the resize or reset. A single correct screenshot can miss a stale frame.

## 9. Direct3D 9

A Direct3D 9 device owns a Direct3D 11 device and draws through its immediate context
([`d3d9_device.hpp`](../src/d3d9/d3d9_device.hpp)). Everything past that context is the path the earlier sections
describe, so this layer holds only what Direct3D 9 does differently.

- **State.** A game sets render states, texture stages, transforms and lights one value at a time. The device keeps
  them ([`d3d9_device_state.hpp`](../src/d3d9/d3d9_device_state.hpp)) and makes the Direct3D 11 state objects at the
  draw that needs them ([`d3d9_state.cpp`](../src/d3d9/d3d9_state.cpp)). State blocks save and restore them through
  the device's own calls ([`d3d9_state_block.cpp`](../src/d3d9/d3d9_state_block.cpp)).
- **Shaders.** A game's vertex or pixel program is translated into shader model 5 DXBC
  ([`d3d9_shader_translator.cpp`](../src/d3d9/d3d9_shader_translator.cpp)), which airconv converts like any other. The
  translation happens at the first draw that needs it, because a vertex program's inputs come from the vertex
  declaration in use, and the result is kept.
- **Fixed function.** A draw without a shader gets a program generated from the state
  ([`d3d9_ff_program.cpp`](../src/d3d9/d3d9_ff_program.cpp)), written as the shader model 2 program a game could have
  made. What only changes a value, such as a light that moves, is a constant, so the program stays the same.
- **Resources.** A managed texture keeps its bytes in the CPU's memory, where a lock writes them, and the changed part
  is uploaded ([`d3d9_texture.cpp`](../src/d3d9/d3d9_texture.cpp)). A buffer is either written in place or kept as a
  copy in the CPU's memory ([`d3d9_buffer.hpp`](../src/d3d9/d3d9_buffer.hpp)). Vertices passed with the draw go through
  a ring of upload memory.
- **Presentation.** `Present` and `Reset` keep Direct3D 9's own rules for back buffers over the shared presenter
  ([`d3d9_swapchain.cpp`](../src/d3d9/d3d9_swapchain.cpp)).
