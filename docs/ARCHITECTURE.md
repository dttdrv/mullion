# Architecture

This document is a map of Mullion's code for someone about to change it: where each part lives, what it owns, what
crosses each boundary, and the invariants each layer keeps. How a change is prepared is in
[CONTRIBUTING.md](../CONTRIBUTING.md), the rules for the code are in [CODE.md](CODE.md), how a change is tested is in
[TESTING.md](TESTING.md), and how a failure is investigated is in [DEBUGGING.md](DEBUGGING.md).

## 1. The overall shape

[`mullion.dll`](../src/mullion/meson.build) owns device creation, the DXGI factory, adapters and displays,
internal shaders, [compiler workers](../src/mullion/mullion_compile.cpp) and shared recording code. Direct3D 9,
10 and 11 link to it directly. Direct3D 12 reaches it through `d3d12core.dll`. Each Windows process loads
one copy for its architecture. Install the DLLs together from the same build.

The [DXGI loader](../src/dxgi/dxgi_loader.cpp) keeps the five public exports and passes its own module
handle to [the renderer](../src/dxgi/dxgi.cpp). NGX looks for its files relative to the DXGI library the
application loaded. Vendor selection happens on first use and lasts as long as the renderer does.

Direct3D 9, 10 and 11 enter the [immediate recorder](../src/mullion/mullion_immediate.hpp) with an explicit
API identity. It implements the Direct3D 11 interfaces that state and resource calls still use. Direct3D 12
records replayable command lists and submits them to application-created queues. Both paths use the same
pass and draw records and the same [Metal bridge](../src/winemetal).

### Following a draw

Take a triangle list with three vertices, one instance and no index buffer. There is no predication, geometry
shader or tessellation in this example.

| What the game calls | Where to follow it |
|---|---|
| Direct3D 9 `DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1)` | [`draw_vertices`](../src/d3d9/d3d9_device_draw.cpp) sends the topology and three vertices together. For a fan it uploads triangle indices and sends their buffer, format and byte offset with the draw. |
| Direct3D 10 `Draw(3, 0)` | [`MTLD3D10Device::Draw`](../src/d3d10/d3d10_device.cpp) passes the vertex count and first vertex to `RecordVertices`. [`d3d10core.cpp`](../src/d3d10/d3d10core.cpp) creates the device. |
| Direct3D 11 `Draw(3, 0)` | [`DrawDirect`](../src/d3d11/d3d11_context_impl.cpp) records an operation. On the encoding thread it resolves the render pass barrier and calls `ArgumentEncodingContext::drawPrimitives`. |
| Direct3D 12 `DrawInstanced(3, 1, 0, 0)` | [`DrawInstanced`](../src/d3d12/d3d12_command_list.cpp) prepares the draw and appends it to the pass in the command allocator as the game records the list. |

All four APIs use [`InputTopology`](../src/mullion/mullion_state.hpp). Binding a new value records the Metal
primitive and patch size once. The original value stays available for queries, strip cuts and adjacency.
Direct3D 9 binds the primitive and any index source under the same lock as the draw. Direct3D 10 and 11
can change each binding independently. Direct3D 12 bundles record topology changes even when the value
matches the previous binding, since they may replay against another command list.

Both recording paths call [`AppendDirectDraw`](../src/mullion/mullion_context.hpp) with a `RenderEncoderData` and
the same four draw arguments. The caller supplies the storage. If the preceding batch of GPU addresses is still the
last allocation in the block and the draw fits, the two become one `WMTRenderCommandDrawWithAddresses`. Otherwise
the draw gets its own `WMTRenderCommandDraw`. A pass can span blocks, so a pointer to its last command alone cannot
tell us whether that command can grow.

The [bridge](#6-the-bridge) reads both forms in
[`read_render_commands`](../src/winemetal/unix/metal_encoders.c). It sets the addresses before drawing.
Even when a missing pipeline suppresses the draw, later draws still inherit the bindings.
Check a [record layout](../src/winemetal/winemetal.h) change against this reader and
[both recording paths](TESTING.md#checking-a-shared-draw).

The [input assembler](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm)
wraps addresses at 32 bits (§8.19.1). Metal 4 wraps a direct draw's vertices and instances the same way.

### Ownership

| Directory | Owns |
|---|---|
| [`src/dxgi`](../src/dxgi) | adapters, outputs, factories and swap chain creation |
| [`src/d3d11`](../src/d3d11), [`src/d3d10`](../src/d3d10) | the Direct3D 11 and 10 interfaces, their contexts and D3D11On12 |
| [`src/d3d9`](../src/d3d9) | the Direct3D 9 device, state, fixed-function pipeline and shader translator |
| [`src/d3d12`](../src/d3d12) | the Direct3D 12 device, command lists, queues, descriptors, pipelines and resources |
| [`src/mullion`](../src/mullion) | device, submission, command records, buffers and textures, presentation, compiler and shader cache |
| [`src/airconv`](../src/airconv) | shader conversion from DXBC and DXIL to Metal IR |
| [`src/winemetal`](../src/winemetal) | the bridge: Metal objects on the Windows side, and their native implementation in [`unix/`](../src/winemetal/unix) |

DXGI supplies the Metal device. Each [Mullion device](../src/mullion/mullion_device.cpp) retains it and owns
one command library, its mesh limits and the depth-stencil states shared by its pipelines. At state creation
the device resolves each combination of present and read-only planes to a Metal handle. Equivalent combinations
share a handle. Both recorders select it with the bound view's plane flags. The [immediate device](../src/mullion/mullion_immediate_device.hpp)
adds a queue and owns the [blend equations](../src/mullion/mullion_blend.hpp) that pipelines use. The queue drains
before either the blend equations or the command library are destroyed. A [Direct3D 12 feature probe](../src/d3d12/d3d12_device.cpp)
borrows the adapter's Metal handle. Only a successful device request needs the command library. Creating
a Direct3D 12 device never starts the immediate recorder's threads.

D3D11On12 joins the two paths. It creates a Direct3D 11 device with its own queue, shares resources with the
Direct3D 12 device, and orders the two queues through fences and shared events
([`d3d11_on12.cpp`](../src/d3d11/d3d11_on12.cpp)).

**Processes.** The native library is always arm64. An ARM64 game calls it through the ARM64 half of the ARM64X DLLs and
an x64 game through the ARM64EC half, so an emulator such as FEX translates the game's own code and Mullion's runs
natively. A 32-bit game loads separate i386 DLLs, which the emulator translates along with the game, and which call
the same native library. When [comparing timings](TESTING.md#10-performance), record the game's architecture
and emulator separately from Wine's architecture.

## 2. Recording, submission and completion

Recording, submission to Metal, completion on the GPU and the moment the CPU can see the result are four separate
events, and a change keeps them apart.

**Draw state.** Direct3D 11 creates separate state objects. Direct3D 12 includes that state in a pipeline.
Both use [the same mappings](../src/mullion/mullion_state.hpp) and
[`SetRenderTargetBlend`](../src/mullion/mullion_blend.hpp) to describe a color attachment.
At draw time the [Direct3D 11 context](../src/d3d11/d3d11_context_impl.cpp) and
[Direct3D 12 command list](../src/d3d12/d3d12_command_list.cpp) supply the pass dimensions and the viewports
the application set. [`Viewports`](../src/mullion/mullion_viewport.hpp) keeps Metal's viewport and scissor
counts equal. An empty scissor prevents drawing through an unset slot. A direct vertex shader without
a viewport index can use one Metal slot when the application sets at most one viewport. Geometry, mesh,
tessellation and instanced views retain the full array. Changing the pipeline can change the number of
slots, so the two recorders rebind both arrays together.

**Recording a command.** Follow an ordinary indexed draw from
[Direct3D 11](../src/d3d11/d3d11_context_impl.cpp) or [Direct3D 12](../src/d3d12/d3d12_command_list.cpp).
Both call [`RecordCommand<wmtcmd_render_draw_indexed>`](../src/mullion/mullion_pass.hpp). The command's
type selects the render, compute or blit list at compile time. `AppendCommand` allocates the record from
the caller's storage and links it at the tail. The caller fills in the draw arguments.

The [Direct3D 11 encoding context](../src/mullion/mullion_context.hpp) consumes the pass once. The
[Direct3D 12 allocator](../src/d3d12/d3d12_command_allocator.hpp) holds a recording that can run again.
Only the latter counts commands for the queue's scheduling decisions. A non-indexed draw can extend a
buffer offset record (`AppendDirectDraw`). Compute work that prepares an indirect draw goes on the
render pass's separate list of commands to run first (`EncodeBeforeRender`).

**Clearing an unordered access view.** [Direct3D 11](../src/d3d11/d3d11_context_impl.cpp) records a single
operation that owns the resource, values and any rectangles until execution. The encoding thread tracks the
resource when it binds the view. [Direct3D 12](../src/d3d12/d3d12_command_list.cpp) reads the descriptor
while recording the list and retains its own barriers, sparse writes and blit paths.

[`ClearUAV`](../src/mullion/mullion_command_clear.hpp) handles both the whole view and clipped rectangles.
[Buffer rectangles](../src/mullion/mullion_clear_regions.hpp) count elements. A structured element spans
all its words. The Direct3D 12 descriptor keeps the byte stride even when its 32-bit length cannot hold
the whole view. A typed element is a texel in the bound window. The [buffer](../src/mullion/mullion_buffer.cpp)
keeps the format and write access in the view key. Each allocation creates the Metal texture for that
key and window on first use. A raw buffer binding includes the
allocation and view offsets in bytes. An array view selects its own layers. Only a volume needs a first
depth slice in the [shader](../src/mullion/mullion_command.metal).
[`PassRecorder`](../src/mullion/mullion_command_context.hpp) asks the device library for a kernel on the first
clear that uses it and keeps that pipeline for later clears.

**Describing the pass.** [`BuildRenderPassInfo`](../src/mullion/mullion_render_pass.hpp) copies the
attachments, load and store actions, clear values, resolve targets, sample count and dimensions into the
bridge description. [Direct3D 11](../src/mullion/mullion_context.cpp) selects a visibility window for
readback. [Direct3D 12](../src/d3d12/d3d12_command_queue.cpp) takes the visibility buffer and sample
positions from the recorded pass. Both use the same overload for a standalone resolve. It keeps the
multisample source unless the pass marks it for discard.

**Sending a render pass to Metal.** [`RenderPassCommands`](../src/mullion/mullion_render_pass.hpp)
puts the label, fence waits, buffer bindings and any argument preparation before the draws. A complete
pass crosses the bridge once. The native encoder borrows the commands for that call.
The same [attachment code](../src/winemetal/unix/render_pass_descriptor.h) sets up both descriptors.
When a slot stops resolving, it clears the old resolve target even if the slot still has a color texture.

The Direct3D 11 context consumes its commands once and can append fence updates to the last draw.
Direct3D 12 can execute a list on two queues at once. Each execution supplies its own bindings and
fences and leaves the recorded list intact. When a pass continues into the next list, the queue keeps
the encoder open until the last part supplies its draws.

**Sending dispatches and copies.** [`EncodeComputePass`](../src/mullion/mullion_render_pass.hpp)
sends a label, fence waits, initial bindings, the recorded commands and fence updates in order. Only
the recorded commands belong to the pass. Each execution supplies the other lists and lends them to
[the bridge](#6-the-bridge) for one call. Even a 32-bit caller uses eight bytes per list address.

[Direct3D 11](../src/mullion/mullion_context.cpp) supplies the addresses of constants and shader arguments
as they change. [Direct3D 12](../src/d3d12/d3d12_command_queue.cpp) supplies the sparse buffer when needed. A copy uses the compute encoder. Its waits cover dispatch, copy and
acceleration structure work. A Direct3D 12 segment can leave the encoder open when it has no fence
to signal. Dispatches split into parts still need their own sequence of barriers.

**Direct3D 11.** A context call validates the state it needs and records an operation, which captures that state
([`d3d11_context_impl.cpp`](../src/d3d11/d3d11_context_impl.cpp)). Draws with geometry shaders or tessellation choose
their own paths here. The immediate context appends operations to its current command chunk
([`d3d11_context_imm.cpp`](../src/d3d11/d3d11_context_imm.cpp)). A deferred context records the same operations into a
command list that the immediate context later executes ([`d3d11_context_def.cpp`](../src/d3d11/d3d11_context_def.cpp)).

The [queue](../src/mullion/mullion_command_queue.cpp) creates its shared event, fence and Metal 4 queue before
starting either worker. The encoder runs each chunk's operations against
[`ArgumentEncodingContext`](../src/mullion/mullion_context.cpp).
Metal 4 can split a chunk into several command buffers to put an event between them. A queue signal covers
earlier GPU work. A buffer's feedback covers only its own commit. The [bridge](../src/winemetal/unix/metal_encoders.c)
keeps one completion group per chunk. Every accepted segment enters before submission and leaves after writing
its feedback. The encoder publishes the chunk to the completion thread after the final submission.

The completion thread normally waits for the queue signal. Counters and profiling need feedback from every
segment. If the last buffer fails before the signal, the thread still waits for the accepted work. It then
runs readbacks and callbacks, resets the chunk and advances the sequence number that permits allocation reuse.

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

The tracker keeps the first and latest readers and a bit for each of the 64 distances before the latest. A draw can
read in both stages before a later draw in the same pass writes in the vertex stage. The first of 63 preceding
readers is then 64 positions behind the fragment read, but its fence still matters to the vertex write.
The [scheduler](../src/mullion/mullion_deptrack.cpp) remembers two sets for each of the last 64 encoders.
One records which recent encoders it already waits for. The other records the independent ends of all work
through that encoder. At distance 64 the second set covers the entire older prefix. A new encoder visits its
direct dependencies from newest to oldest and skips work they already cover. A [host test](../tests/host/resource_access.cpp)
checks both the order and the absence of redundant waits against the full graph across four wraps of the fence pool.

**What a command keeps alive.** A command runs later on the encoding thread, so what it points at has to live until then.
A reference count per command would make two threads write the same number at every draw, so one reference serves many
commands: a vertex or constant buffer is held once a pass, and the memory behind a dynamic buffer once a chunk. The device
keeps samplers and depth-stencil tables alive until its queue stops. Rasterizer commands capture the
[Metal state](../src/mullion/mullion_command.hpp) by value, including any depth bias for the current attachment. A change
that replaces an object behind such a pointer records a new reference first.

**Direct3D 12.** A command list records its commands into memory its allocator owns, and `Close` ends the list
([`d3d12_command_list.cpp`](../src/d3d12/d3d12_command_list.cpp),
[`d3d12_command_allocator.hpp`](../src/d3d12/d3d12_command_allocator.hpp)). A bundle keeps its calls and replays them
against the state of the list that executes it.

`ExecuteCommandLists` saves the start of each recording and a reference to its allocator in
[`RecordedList`](../src/d3d12/d3d12_command_queue.cpp). The application can [reset the list][list-reset] while
those commands are still executing. Looking up the recording on the list later could run the next frame's commands.

The queue decides which passes can share an encoder across lists (`PlanJoins`) and which fences each pass needs
(`NextSync`). `EncodePass` sends the recorded commands to the bridge. `EncodeParallel` can distribute eligible
passes across several encoding threads. The completion thread resolves results the CPU reads and releases the
references held for that work.

A fence wait can hold later work on the queue. Once the queue knows which committed signal will reach the
value, it can let the GPU wait on a shared event (`Follow`). The CPU need not wait for the signal to complete.
Destroying the queue can cancel work still held on it. Its allocators are then released without completion
callbacks.

Waiting for its lists before an allocator is reset is the application's duty, as
[`ID3D12CommandAllocator::Reset`][allocator-reset] specifies. An allocator reset earlier logs an error and leaves what
its lists recorded to the queues, which keep it until the work they were given has completed.

[list-reset]: https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-reset
[allocator-reset]: https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset

**Threads.** Direct3D 11's queue owns an encoder and a completion thread. The first pending fence notification or
`Flush1` event starts a [listener](../src/mullion/mullion_fence.cpp). A value the GPU has reached can signal the
application's event immediately. Direct3D 12 uses the same listener implementation for shared fences. Ordinary
Direct3D 12 fences need no listener. Its queues have a thread for held work, a completion thread and a watchdog.

Both APIs use the [compile queue](../src/mullion/mullion_compile.hpp) for shader and pipeline jobs. A thread
that needs the result can run a job that has yet to start ([section 5](#5-shader-conversion-and-caches)).
The bridge attaches a layer to a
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

Metal [zeroes fresh device buffers](https://developer.apple.com/documentation/metal/mtldevice/makebuffer%28length%3Aoptions%3A%29).
Direct3D 10 and 11 can read a new private buffer without waiting for a second fill.
The [texture initializer](../src/mullion/mullion_resource_initializer.cpp) creates its queue and command
storage on the first upload or clear. Pending zero copies take the largest source at encoding, so a larger
texture can join the batch without submitting the earlier copies.

A full clear of a depth buffer also takes a new allocation, but only if something read the old one since it was drawn, as
with a shadow map that is sampled and then drawn again. Otherwise it is cleared in place, which costs no memory and lets
the pass before it skip its store.

Direct3D 12 creates committed, placed and reserved resources ([`d3d12_device.cpp`](../src/d3d12/d3d12_device.cpp)).
A placed resource is checked against its heap's bounds and alignment, and a reserved resource needs Metal's
placement sparse support, which sets the tiled resources tier. A buffer leaves the GPU address lookup table
when the application releases it. Its storage stays alive until earlier work on every queue retires
([`d3d12_buffer.cpp`](../src/d3d12/d3d12_buffer.cpp)). Whether the application can map it depends on its
heap's CPU access.

A 32-bit process can receive a Metal buffer whose contents lie above its address range. The first
[`Map`](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12resource-map)
reserves a view in the process. The [bridge](../src/winemetal/unix/metal_device.c) maps the same pages
there. Nested maps share the view until the last `Unmap`. A buffer already backed by accessible pages
uses them directly. A view that cannot fit fails with `E_OUTOFMEMORY`.
[Host buffers](../src/mullion/mullion_buffer.hpp) use Metal storage directly where the process can address it.
When Metal wraps guest pages, a command buffer or texture view can outlive the original buffer owner.
The [no-copy deallocator](../src/winemetal/unix/metal_device.c) returns each mapping to the guest after
Metal releases its last reference. The guest frees completed mappings in batches after submissions, during
idle cleanup and before allocating more pages. Under pressure it can commit pending removals and retry once.

Direct3D 9 through 12 share [one residency implementation](../src/mullion/mullion_resident.hpp).
Each runtime module keeps a set for its queues on the system GPU. Allocations join at creation and leave
after their last owner, including a pool or a queued submission, lets go. Each submission commits the
pending changes, including submissions previously held by a fence. Dropping an allocation before its
first commit cancels its addition. When memory runs short a retry can commit removals alone.

Direct3D 9 through 11 use the set within the memory budget. Above it the encoders name only what they use.
Command buffers also cover resources outside the set, including frames shared by the two async presentation
queues. Sparse mappings run on a separate Metal 4 queue, ordered explicitly against the work around them.
Direct3D 12 keeps the mapped heaps in a separate set for each device. A submission keeps its own
mapping table snapshot through completion, even if a later remap has replaced the cached table.

The device's internal command library owns its pipelines. Commands borrow those states. Direct3D 12
retires the Metal states of each application pipeline together, including all of its graphics variants.
Indirect resolvers and ray tracing function tables also follow earlier queue work.

The Direct3D 12 [pipeline library](../src/d3d12/d3d12_pipeline_compute.cpp) validates the entire
serialized input when opened. [The caller keeps that memory valid](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device1-createpipelinelibrary)
until the library is released. The first request for a shader copies it into owned Metal data shared by
every pipeline that uses it. A loaded pipeline can survive the library and its input.

[The pass recorder](../src/mullion/mullion_command_context.hpp) selects a local pipeline command
when the Direct3D 9 through 11 queue has detached its set. The native reader then registers the state
on that command buffer. Presentation always takes that path because its pipeline can change on resize.

**Texture reuse.** [Direct3D 11](../src/d3d11/d3d11_texture_device.cpp) and
[Direct3D 12](../src/d3d12/d3d12_texture.cpp) decide which allocations they can recycle.
Each device has its own [`TexturePool`](../src/mullion/mullion_texture_pool.cpp).
The pool holds a reference to each returned allocation and gives the newest match to the next request
with the same Metal description. The application gets a new resource. Eviction removes the allocation
from the pool under the lock and releases the device's references after unlocking.

**Texture views.** [The key](../src/mullion/mullion_texture.hpp) holds the format, type, mip range
and array slices in 64 bits. Writing a CPU descriptor needs no entry on the texture. An allocation
[creates a Metal view](../src/mullion/mullion_texture.cpp) when an encoder or GPU descriptor first
needs it. The first four views fit inline. The texture lock serializes new views. Readers use published
pointers and can finish a lookup in a previous table after growth. The allocation owns its views until
it becomes idle or the presenting command takes the old references.

Direct3D 12 handles ordering on explicit command lists. Its texture allocations omit the implicit context's
per-subresource trackers. Direct3D 11 wrapping the same Metal texture gets its own tracking state, including
through D11On12. Sharing a texture transfers no tracking policy.

When an application asks for a texture view without supplying a description,
[`WholeTextureView`](../src/mullion/mullion_whole_view.hpp) fills the dimensions the APIs have in common.
For example, a 3D shader resource view needs the mip count. A 3D render target view needs the depth at
the first mip instead.

[Direct3D 11](../src/d3d11/d3d11_resource_helper.cpp) handles cube textures and rejects a multisampled
unordered access view. [Direct3D 12](../src/d3d12/d3d12_resource_helper.cpp) sets the default component
mapping for a shader resource view and handles multisampled unordered access separately. Both reject a
3D depth stencil view. Passing a [null resource](../src/d3d12/d3d12_device.cpp) with a shader resource
view description takes a different path from omitting the description for a texture.

## 4. Descriptors and root arguments

This boundary connects the API's state, the CPU's encoding, GPU memory and the loads the converted shaders make.

The [CPU handle](../src/d3d12/d3d12_descriptor_heap.hpp) has the width of a pointer. On 64-bit targets
it packs the heap and index. In a 32-bit process it names a slot in the heap's storage. A table maps the
slot's page back to its heap. GPU handles remain 64 bits. A shader-visible heap takes ownership only
after its buffer is mapped and its GPU address registered. A failed map leaves no address to unregister.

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

**Vertex inputs.** [Direct3D 9](../src/d3d9/d3d9_shader.cpp) and [Direct3D 10](../src/d3d10/d3d10_device.cpp)
create input layouts through Direct3D 11. The [Direct3D 11 cache](../src/d3d11/d3d11_pipeline_cache.cpp) and
the [Direct3D 12 graphics pipeline](../src/d3d12/d3d12_pipeline_graphics.cpp) call
[`ExtractInputLayout`](../src/mullion/mullion_input_layout.hpp). It matches elements to the shader signature
and computes offsets separately for each slot. Even an element the shader never reads affects where the
next appended element starts.

The [Direct3D 11 device](../src/d3d11/d3d11_device.cpp) picks the slot and element limits from the feature
level. Elements in one slot must agree on classification and step rate. Direct3D 12 supplies its own slot
limit and skips the input assembler for a mesh pipeline.

## 5. Shader conversion and caches

[`airconv_public.h`](../src/airconv/airconv_public.h) is the converter's interface. `SM50Initialize` reads a DirectX
container, takes its DXBC tokens or its DXIL part, and produces the shader's state and reflection: the `SM50` and
`dxbc` names are historical and cover both formats. DXBC is decoded into control flow from its tokens. DXIL keeps its
LLVM bitcode, whose resources and operations are read, and its body is joined to the stage around it
([`dxil_converter.cpp`](../src/airconv/dxil_converter.cpp)). Both become an LLVM module for Metal's AIR target, which
is verified, optimized and written as a Metal library ([`airconv_context.cpp`](../src/airconv/airconv_context.cpp)).
Both converters emit Metal operations through [`AIRBuilder`](../src/airconv/nt/air_builder.hpp).
For a vertex input, follow [`FetchVertexElement`](../src/airconv/vertex_fetch.cpp) from the buffer,
offset and byte length to the four values the shader sees.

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

Direct D3D11 and D3D12 draws share the same limit on object threadgroups.
[`CutTessellation`](../src/mullion/mullion_tessellation.hpp) sets it once per pipeline, allowing for both payload and
mesh output on [Apple7 and Apple8](https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf#page=10).
[`draw_mesh_parts`](../src/winemetal/unix/metal_encoders.c) splits a grid that exceeds the limit, even when a single
instance is too large. The object shader adds the first patch group, instance and workload of each part to its local
coordinates. When a group of patches needs several grids, its grids run consecutively before the next group and
then the next draw instance (Direct3D 11.3, 11.7.9). Indirect draws use the same order with a zero origin. Stream
output counts and writes the same sequence of patches across all parts.

**Floating point.** Games often draw the same geometry twice with two shaders, first for depth and then for color, and
expect the same depth from both. Before the rasterizer, whatever the position and the clip and cull distances depend on
is therefore computed exactly as written, and `ContractOutsidePosition`
([`airconv_context.cpp`](../src/airconv/airconv_context.cpp)) frees the rest. Pixel and compute shaders may be reordered,
except for what they mark `precise`. A DXBC `mad` there becomes Metal's fused operation, and a separate `mul` and `add`
stay separate.

Converted shaders are cached by each API, and in a persistent cache both share:

- Direct3D 11 keeps the variants of each shader and queues each new one for compilation
  ([`d3d11_pipeline_cache.cpp`](../src/d3d11/d3d11_pipeline_cache.cpp)).
- Direct3D 12 keys each compilation on the shader, the converter's version, the device and the arguments
  ([`d3d12_pipeline_graphics.cpp`](../src/d3d12/d3d12_pipeline_graphics.cpp)). When the persistent cache is
  available, threads that miss on the same key wait for one another, and the cache is checked again before
  conversion. With it disabled, each miss converts. A later sampler can require a new pipeline only when a
  stage can read it. A static sampler is already known at creation. Directly indexed heaps and volatile
  tables are checked again at submission. A pipeline that only loads texels needs no sampler variant.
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

Every call from Windows code to Metal is defined once in [`winemetal_calls.h`](../src/winemetal/winemetal_calls.h).
Its entry generates the [C prototype](../src/winemetal/winemetal.h), the
[parameter block](../src/winemetal/winemetal_thunks.h), the [Windows thunk](../src/winemetal/winemetal_thunks.c)
that packs the arguments for Wine's Unix call, the [`WMT` method](../src/winemetal/Metal.hpp) with its ownership and
the [native unpacker](../src/winemetal/unix/dispatch.c). Append new calls: position determines the call number on
both sides.

Each render, compute or blit pass crosses with a linked list of [`wmtcmd_base` records](../src/winemetal/winemetal.h).
Each list has [one reader](../src/winemetal/unix/metal_encoders.c) for both Metal versions. The other native files
follow the subject: [devices, resources and pipelines](../src/winemetal/unix/metal_device.c),
[MetalFX](../src/winemetal/unix/metalfx.c), [windows and displays](../src/winemetal/unix/window_display.c),
[sharing and waits](../src/winemetal/unix/ipc_sync.c), [diagnostics](../src/winemetal/unix/diagnostics.c) and
[shader conversion](../src/winemetal/unix/airconv_bridge.c).

The bridge keeps three contracts:

- **Representation.** Handles, pointers, parameter layouts and call indices are the same on both sides across arm64,
  ARM64EC, x86-64 and i386 (`_Alignas(8)` fixed-width parameter blocks).
- **Ownership.** `WMT::Reference` either retains a handle it is given or takes over one a call returned already
  retained, declared per call in `winemetal_calls.h` (`OWN` vs `BORROW`).
- **Conversion.** Only the five `SM50Compile*` calls convert nested guest pointer chains for 32-bit callers
  ([`unix/airconv_bridge.c`](../src/winemetal/unix/airconv_bridge.c)). Matching structure sizes do not show that a
  pointer, the lifetime of what it points to, or a result crossed correctly.

The compiled PE and Unix libraries keep the filenames `winemetal.dll` and `winemetal.so` so existing Wine prefixes,
installers, `WINEDLLOVERRIDES`, and launchers keep working without a forwarding stub. The private exports and call
indices can change together in a build. Install all its Direct3D DLLs and both bridge halves together, including
the i386 DLLs when using WoW64. The release job [checks the package](../.github/check-package.py) and records
the library checksums in the installer after signing. The v0.6-alpha installer predates these checks.
For local builds, install the selected architectures from one source revision into an empty staging directory.

When Mullion is not cross-compiled, [`src/nativemetal`](../src/nativemetal) builds the same native sources into a macOS build without Wine.

## 7. Presentation

[DXGI](../src/dxgi/dxgi_factory.cpp) reserves each flip-model window for one swap chain.
The [reservation](../src/dxgi/dxgi_flip_window.hpp) lasts through the last queued present. A replacement waits
for that window to become free even if the old and new chains use different queues. Work submitted after the
last present can continue. If the application still owns the chain, creation returns `E_ACCESSDENIED`.

The [immediate](../src/d3d11/d3d11_swapchain.cpp) and [explicit](../src/d3d12/d3d12_swapchain.cpp) paths
share a [presenter](../src/mullion/mullion_presenter.cpp) that handles scaling and gamma.
Both the synchronous and asynchronous presenters send the frame, optional gamma table, color settings,
pipeline, viewport and triangle as [one draw](../src/mullion/mullion_presenter.hpp). Those commands
borrow the frame data only until the call returns.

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

### Metal 4

Direct3D 9 through 12 record the same Metal commands. On macOS 26 and later, Apple silicon runs them on
Metal 4. The bridge [targets macOS 15](../macos-min.txt). Its experimental [adapter](../src/winemetal/unix/metal3_backend.c)
executes the same commands with earlier APIs. The [Wine host](../README.md#requirements) has its own minimum.

The [command and ray kernels](../src/mullion/meson.build) build from one set of sources. The renderer selects
the library for the host's [shader language](../src/mullion/mullion_info.cpp) when creating a device. Shader
caches and pipeline archives distinguish Metal 4.0 from 3.2. The same versions apply to 32-bit and 64-bit Windows programs.

[Apple's feature tables](https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf#page=6), note 9, list
placement sparse buffers and textures on Apple7 Macs and Apple8 or later. The [bridge](../src/winemetal/unix/metal_device.c)
uses that family query on macOS 26.0–26.3 and `supportsPlacementSparse` from 26.4. Mullion also checks for 64 KiB tiles.
Without placement support or the right tile size, the [Direct3D feature level](COMPATIBILITY.md) is at most 11_1.

[Address-driven acceleration structure builds](../src/d3d12/d3d12_acceleration_structure.hpp) require Metal 4
and Apple9 or later. On M1 and M2 the [compute builder](../src/mullion/mullion_bvh.h) writes a bounding volume
hierarchy in GPU memory. [Inline queries](../src/airconv/airconv_ray_query.h) and [ray pipelines](../src/mullion/mullion_ray.metal)
traverse it on the same queue. This also supplies ray tracing on the earlier host path. Verify actual hits, misses
and traversal order on the target GPU. A successful build alone [can hide missing intersections](https://github.com/dttdrv/mullion/commit/436167f7a2d4a7d319aecacdd78f2bd210276b1e).

An inline ray query against a null view must miss. The [device](../src/d3d12/d3d12_device.cpp) builds an
empty scene once, at the first pipeline with an inline query or the first ray-tracing pipeline. Cached
reflection records the same requirement. Creating a device and drawing ordinary geometry need no such build.

The vertex and pixel shaders can bind different buffers at the same slot. Direct3D 11 gives
each stage its own argument table. Direct3D 12 assigns disjoint slots and can share a table.
[`AppendAddress`](../src/mullion/mullion_pass.hpp) records the stage, slot and GPU address for either API.
The address identifies the view that received the allocation. A later draw may grow the arena and use a
different view of the same memory. Replaying a list must keep each original address.

The address alone does not keep memory available to the GPU. The command chunk holds Direct3D 11's storage
through completion. If the device residency set is detached, the pass names the argument buffer itself.
The Direct3D 12 device holds the recording buffers. When the [bridge](../src/winemetal/unix/metal_encoders.c)
recycles an argument table, it clears every buffer slot written by address or by resource ID, including
the visible function table used for ray tracing.

### MetalFX

The [NGX implementation](../src/nvngx/nvngx_d3d12.cpp) translates game requests to MetalFX. The [command list](../src/d3d12/d3d12_command_list.cpp) records inputs, sizes and history resets. [`ChooseTemporalUpscale`](../src/mullion/mullion_scaler.cpp) decides for D3D11 and D3D12 how the depth and motion vectors reach the scaler. The [native bridge](../src/winemetal/unix/metalfx.c) creates and encodes the MetalFX objects.

| Game request | MetalFX operation | Conditions to check |
|---|---|---|
| Super Resolution | Temporal upscaling | Device support, input and output sizes, motion vectors and depth. |
| Ray Reconstruction | Denoised temporal upscaling | The game supplies `nvngx_dlssd.dll`. The bridge queries denoised scaler support. |
| Frame Generation | Frame interpolation | The game supplies `nvngx_dlssg.dll`. Mullion currently uses macOS 27's [internally managed previous frame](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatordescriptor/requiresprevcolortexture). |

The [MetalFX test](../tests/d3d12/d3d12_metalfx.cpp) changes input sizes and checks frame history. For a history error, compare consecutive outputs across the resize or reset. A single correct screenshot can miss a stale frame.

## 9. Direct3D 9

The [Direct3D 9 adapter](../src/d3d9/d3d9_on12.cpp) requests an immediate device with `ImmediateApi::D3D9`.
It holds the device through its Direct3D 11 interface and records [draws](#following-a-draw) directly.

- **Adapter queries.** [The D9 factory](../src/d3d9/d3d9_direct3d.cpp) asks the immediate recorder for the adapter's
  feature level without creating a device. It reads the Metal format capabilities on the first format query.
  The factory and a live Direct3D 11 device apply the [same feature-level and sample-count rules](../src/d3d11/d3d11_format.hpp).
  A depth texture can use different formats for the depth target and its shader view, so the factory checks both.
- **State.** A game sets render states, texture stages, transforms and lights one value at a time. The device keeps
  them ([`d3d9_device_state.hpp`](../src/d3d9/d3d9_device_state.hpp)). The [draw](../src/d3d9/d3d9_state.cpp) binds
  depth-stencil, rasterizer and blend values directly. An animated bias changes the value without allocating a
  rasterizer object per setting. State blocks save and restore settings through
  the device's own calls ([`d3d9_state_block.cpp`](../src/d3d9/d3d9_state_block.cpp)).
- **Shaders.** A game's vertex or pixel program is translated into shader model 5 DXBC
  ([`d3d9_shader_translator.cpp`](../src/d3d9/d3d9_shader_translator.cpp)), which airconv converts like any other. The
  translation happens at the first draw that needs it, because a vertex program's inputs come from the vertex
  declaration in use, and the result is kept.
- **Fixed function.** A draw without a shader gets a program generated from the state
  ([`d3d9_ff_program.cpp`](../src/d3d9/d3d9_ff_program.cpp)), written as the shader model 2 program a game could have
  made. What only changes a value, such as a light that moves, is a constant, so the program stays the same.
- **Object types.** Vertex and pixel shaders share [`Shader9Base`](../src/d3d9/d3d9_shader.hpp).
  Vertex and index buffers share [`Buffer9Base`](../src/d3d9/d3d9_buffer.hpp).
  [`Texture9Common`](../src/d3d9/d3d9_texture.hpp) takes the storage type as a parameter.
  A cube uses the same storage as a 2D texture. A volume has its own layout.
- **Resources.** A managed texture keeps a CPU copy and uploads the part a lock changed
  ([`d3d9_texture.cpp`](../src/d3d9/d3d9_texture.cpp)). A [draw](../src/d3d9/d3d9_device_draw.cpp) reads the streams
  named by its vertex declaration. Each [vertex or index buffer](../src/d3d9/d3d9_buffer.cpp) tracks whether a draw
  has read its current allocation. Edits can share that allocation until a draw uses it, even if other draws run in
  between. After a read, a write must preserve the bytes earlier draws still need. Vertices passed with the draw go
  through a ring of upload memory.
- **Presentation.** `Present` and `Reset` keep Direct3D 9's own rules for back buffers over the shared presenter
  ([`d3d9_swapchain.cpp`](../src/d3d9/d3d9_swapchain.cpp)).
