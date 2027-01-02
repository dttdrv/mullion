// contract: WriteBufferImmediate writes each 32-bit value to its address, MARKER_IN once the work before has begun,
// MARKER_OUT once it has completed, DEFAULT in order with the list's other work (Microsoft Learn,
// D3D12_WRITEBUFFERIMMEDIATE_MODE); what the GPU reads after the list's next barrier, or a later list reads, holds
// every value written before, the last written to an address. the writes here mix the modes on shared addresses
// between dispatches: a marker then a DEFAULT value and the other way round, markers to one address in a row, values
// read back after a barrier in the same list and by a second list with markers left at the end of the first. word w
// of the marker buffer ends with the last value written to it; the dispatches' own buffer ends with theirs. a copy
// into a marker's word after it, and a dispatch after a barrier on a placed buffer that a larger one on its heap
// covers, leave their values there; a marker before a copy that predication skips is written all the same.
// markers are written with the default configuration, and they add no pass: a list of dispatches and draws whose
// barriers keep their passes going encodes as many render, compute and blit passes with a marker after each dispatch,
// draw and barrier as without them (a marker writes a value and orders no work), and the CPU reads the markers in a
// readback heap once the list has run, as an application reads them after a device removal.
#include "d3d12_encoder_trace.hpp"
#include <map>
#include <vector>

static const char hlsl[] = R"hlsl(
cbuffer Dispatch : register(b0) { uint round; };
RWByteAddressBuffer words : register(u0);
[numthreads(64, 1, 1)] void cs(uint id : SV_DispatchThreadID) { words.Store(id * 4, round * 1000 + id); }
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
float4 ps() : SV_Target { return float4(1, 0, 0, 1); }
)hlsl";

constexpr UINT width = 8, height = 4;

// a red triangle over an 8x4 render target, which a list draws once bound (bind)
struct Drawing {
  ComPtr<ID3D12RootSignature> roots;
  ComPtr<ID3D12PipelineState> pipeline;
  ComPtr<ID3D12Resource> target;
  ComPtr<ID3D12DescriptorHeap> views;

  HRESULT
  make(ID3D12Device *device, const std::string &vs, const std::string &ps) {
    roots = root_signature(device, {});
    if (!roots)
      return E_FAIL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vs), bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = {1, 0};
    HRESULT hr;
    if (FAILED(hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))))
      return hr;
    D3D12_RESOURCE_DESC texture{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        0,
        width,
        height,
        1,
        1,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        {1, 0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
    };
    D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_DEFAULT};
    hr = device->CreateCommittedResource(
        &properties, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
    );
    D3D12_DESCRIPTOR_HEAP_DESC view_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (FAILED(hr) || FAILED(hr = device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&views))))
      return hr;
    device->CreateRenderTargetView(target.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
    return S_OK;
  }

  void
  bind(ID3D12GraphicsCommandList *list) {
    auto view = views->GetCPUDescriptorHandleForHeapStart();
    list->SetPipelineState(pipeline.Get());
    list->SetGraphicsRootSignature(roots.Get());
    list->OMSetRenderTargets(1, &view, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    D3D12_RECT scissor{0, 0, width, height};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  }
};

// one list of dispatches and draws whose barriers keep the passes going, with markers between them when `marked`;
// the encoders it took are what MULLION_TRACE_ENCODERS logs
static int
passes(const std::string &cs, const std::string &vs, const std::string &ps, bool marked) {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList2> list;
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  D3D12_ROOT_PARAMETER parameters[2]{};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[0].Constants = {0, 0, 1};
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  auto compute_roots = root_signature(device.Get(), {2, parameters});
  CHECK(compute_roots ? S_OK : E_FAIL);
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{compute_roots.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> compute;
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));
  Drawing drawing;
  CHECK(drawing.make(device.Get(), vs, ps));
  auto texture_desc = drawing.target->GetDesc();
  auto target = drawing.target;

  constexpr UINT crumbs = 8;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 pixel_bytes;
  device->GetCopyableFootprints(&texture_desc, 0, 1, 0, &footprint, nullptr, nullptr, &pixel_bytes);
  auto pixels = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, pixel_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto worked = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, 64 * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto other = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  // where an application keeps its breadcrumbs: memory the CPU reads after the GPU stopped
  auto marks = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, crumbs * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(pixels && worked && other && marks ? S_OK : E_FAIL);
  CHECK(forget(marks.Get()));

  UINT next = 0;
  auto mark = [&](D3D12_WRITEBUFFERIMMEDIATE_MODE mode) {
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter{marks->GetGPUVirtualAddress() + next * 4, next + 1};
    if (marked)
      list->WriteBufferImmediate(1, &parameter, &mode);
    next++;
  };
  constexpr auto in = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN, out = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
  auto dispatch = [&](UINT round) {
    list->SetComputeRoot32BitConstants(0, 1, &round, 0);
    list->SetComputeRootUnorderedAccessView(1, worked->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
  };
  list->SetComputeRootSignature(compute_roots.Get());
  list->SetPipelineState(compute.Get());
  mark(in);
  dispatch(1);
  mark(out);
  // a UAV barrier between dispatches orders them in their compute pass
  D3D12_RESOURCE_BARRIER uav{D3D12_RESOURCE_BARRIER_TYPE_UAV};
  uav.UAV.pResource = worked.Get();
  list->ResourceBarrier(1, &uav);
  mark(in);
  dispatch(2);
  mark(out);

  drawing.bind(list.Get());
  list->DrawInstanced(3, 1, 0, 0);
  // a UAV barrier after draws that use no UAV, and a transition of a buffer they did not write, keep the render pass
  uav.UAV.pResource = nullptr;
  list->ResourceBarrier(1, &uav);
  mark(out);
  list->DrawInstanced(3, 1, 0, 0);
  transition(list.Get(), other.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
  mark(in);
  list->DrawInstanced(3, 1, 0, 0);
  mark(out);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dst{pixels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dst.PlacedFootprint = footprint;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  // one the list ends with
  mark(out);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  UINT *words;
  CHECK(marks->Map(0, nullptr, (void **)&words));
  for (UINT i = 0; i < crumbs; i++) {
    UINT want = !marked ? ~0u : i < next ? i + 1 : ~0u;
    expect(words[i] == want, "marker %u: %u, want %u", i, words[i], want);
  }
  marks->Unmap(0, nullptr);
  BYTE *image;
  CHECK(pixels->Map(0, nullptr, (void **)&image));
  const BYTE red[] = {255, 0, 0, 255};
  for (UINT y = 0; y < height; y++)
    for (UINT x = 0; x < width; x++)
      expect(
          !memcmp(image + footprint.Offset + y * footprint.Footprint.RowPitch + x * sizeof(red), red, sizeof(red)),
          "pixel %u,%u", x, y
      );
  pixels->Unmap(0, nullptr);
  return verdict();
}

// markers that wait, against what else reaches their buffer: a copy into it after a draw, which goes after them as
// one copy's writes follow another's; a predicated copy that is skipped, which WriteBufferImmediate is not, and a
// DEFAULT value after a marker there; and a barrier on a placed buffer inside a larger one on its heap, after which a
// dispatch writes the marker's word. each case is a list of its own, read back by a last one
static int
orders(
    ID3D12Device *device, ID3D12CommandQueue *queue, ID3D12CommandAllocator *allocator,
    ID3D12GraphicsCommandList2 *list, ID3D12RootSignature *compute_roots, ID3D12PipelineState *compute,
    const std::string &vs, const std::string &ps
) {
  Drawing drawing;
  CHECK(drawing.make(device, vs, ps));
  auto copied = buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COMMON);
  auto predicated = buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  auto skipped = buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  // word 0 a copy's value, the 64 bits at 8 a predicate of zero
  auto source = buffer(device, D3D12_HEAP_TYPE_UPLOAD, 16, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device, D3D12_HEAP_TYPE_READBACK, 20, D3D12_RESOURCE_STATE_COPY_DEST);
  constexpr UINT64 region = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  D3D12_HEAP_DESC heap_desc{2 * region, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  ComPtr<ID3D12Heap> heap;
  CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  D3D12_RESOURCE_DESC desc{
      D3D12_RESOURCE_DIMENSION_BUFFER,
      0,
      2 * region,
      1,
      1,
      1,
      DXGI_FORMAT_UNKNOWN,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  };
  ComPtr<ID3D12Resource> large, small;
  CHECK(
      device->CreatePlacedResource(heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&large))
  );
  desc.Width = 256;
  CHECK(device->CreatePlacedResource(
      heap.Get(), region, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&small)
  ));
  CHECK(copied && predicated && skipped && source && readback ? S_OK : E_FAIL);
  UINT *words;
  CHECK(source->Map(0, nullptr, (void **)&words));
  words[0] = 222, words[1] = 0, words[2] = 0, words[3] = 0;
  source->Unmap(0, nullptr);
  CHECK(forget(readback.Get()));

  auto write = [&](ID3D12Resource *resource, UINT word, UINT value, D3D12_WRITEBUFFERIMMEDIATE_MODE mode) {
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter{resource->GetGPUVirtualAddress() + word * 4, value};
    list->WriteBufferImmediate(1, &parameter, &mode);
  };
  auto next = [&]() -> HRESULT {
    HRESULT hr = submit(device, queue, list);
    if (SUCCEEDED(hr) && SUCCEEDED(hr = allocator->Reset()))
      hr = list->Reset(allocator, nullptr);
    return hr;
  };
  constexpr auto out = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT, plain = D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;

  // the copy may go before the render pass (PreCopy), which the marker must not
  transition(list, copied.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  drawing.bind(list);
  list->DrawInstanced(3, 1, 0, 0);
  write(copied.Get(), 0, 111, out);
  list->CopyBufferRegion(copied.Get(), 0, source.Get(), 0, 4);
  // and a DEFAULT value after a marker while the copy's blit pass is open
  write(copied.Get(), 1, 888, out);
  write(copied.Get(), 1, 999, plain);
  CHECK(next());

  drawing.bind(list);
  list->SetPredication(source.Get(), 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
  list->DrawInstanced(3, 1, 0, 0);
  write(predicated.Get(), 0, 333, out);
  list->CopyBufferRegion(skipped.Get(), 0, source.Get(), 0, 4);
  write(predicated.Get(), 1, 444, out);
  write(predicated.Get(), 1, 555, plain);
  list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  CHECK(next());

  write(small.Get(), 0, 777, out);
  transition(list, small.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  UINT round = 5;
  list->SetComputeRootSignature(compute_roots);
  list->SetPipelineState(compute);
  list->SetComputeRoot32BitConstants(0, 1, &round, 0);
  list->SetComputeRootUnorderedAccessView(1, small->GetGPUVirtualAddress());
  list->Dispatch(1, 1, 1);
  CHECK(next());

  // buffers are back in COMMON after a list, which a copy promotes from
  list->CopyBufferRegion(readback.Get(), 0, copied.Get(), 0, 8);
  list->CopyBufferRegion(readback.Get(), 8, predicated.Get(), 0, 8);
  list->CopyBufferRegion(readback.Get(), 16, small.Get(), 0, 4);
  CHECK(submit(device, queue, list));
  CHECK(readback->Map(0, nullptr, (void **)&words));
  expect(words[0] == 222, "a copy after a marker into its word: %u, want 222", words[0]);
  expect(words[1] == 999, "a DEFAULT value after a marker in an open blit pass: %u, want 999", words[1]);
  expect(words[2] == 333, "a marker before a skipped copy: %u, want 333", words[2]);
  expect(words[3] == 555, "a DEFAULT value after a marker, predicated: %u, want 555", words[3]);
  expect(words[4] == 5000, "a dispatch after a barrier on a placed buffer with a marker: %u, want 5000", words[4]);
  readback->Unmap(0, nullptr);
  return 0;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  auto code = compiler.compile(hlsl, "cs", "cs"), vs = compiler.compile(hlsl, "vs", "vs"),
       ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!code.empty() && !vs.empty() && !ps.empty(), "the shaders do not compile"))
    return verdict();
  if (argc > 2)
    return passes(code, vs, ps, !strcmp(argv[2], "marked"));
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList2> list;
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  D3D12_ROOT_PARAMETER parameters[2]{};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[0].Constants = {0, 0, 1};
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  auto rs = root_signature(device.Get(), {2, parameters});
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(code)};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

  constexpr UINT words = 64;
  auto marked = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, words * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  auto worked = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, words * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 3 * words * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(rs && marked && worked && readback, "the root signature or buffers are refused"))
    return verdict();

  std::map<UINT, UINT> want;
  auto write = [&](UINT word, UINT value, D3D12_WRITEBUFFERIMMEDIATE_MODE mode) {
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter{marked->GetGPUVirtualAddress() + word * 4, value};
    list->WriteBufferImmediate(1, &parameter, &mode);
    want[word] = value;
  };
  auto dispatch = [&](UINT pass) {
    list->SetComputeRootSignature(rs.Get());
    list->SetPipelineState(pso.Get());
    list->SetComputeRoot32BitConstants(0, 1, &pass, 0);
    list->SetComputeRootUnorderedAccessView(1, worked->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
  };
  constexpr auto in = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN, out = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT,
                 plain = D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;

  // the first list: markers and values between dispatches, read back after a barrier
  dispatch(1);
  write(0, 100, in);
  write(1, 101, out);
  write(2, 102, in), write(2, 202, plain); // a marker, then a DEFAULT value
  write(3, 103, plain), write(3, 203, out); // a DEFAULT value, then a marker
  dispatch(2);
  for (UINT i = 0; i < 8; i++)
    write(4, 400 + i, i & 1 ? out : in); // markers in a row
  // several in one call, in the call's order
  D3D12_WRITEBUFFERIMMEDIATE_PARAMETER several[3] = {{marked->GetGPUVirtualAddress() + 5 * 4, 105},
                                                     {marked->GetGPUVirtualAddress() + 5 * 4, 205},
                                                     {marked->GetGPUVirtualAddress() + 6 * 4, 106}};
  D3D12_WRITEBUFFERIMMEDIATE_MODE modes[3] = {out, plain, in};
  list->WriteBufferImmediate(3, several, modes);
  want[5] = 205, want[6] = 106;
  dispatch(3);
  auto first = want;
  transition(list.Get(), marked.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(readback.Get(), 0, marked.Get(), 0, words * 4);
  transition(list.Get(), marked.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  // markers left at the end of the list, which the second list reads
  write(7, 107, out);
  write(0, 300, in);
  transition(list.Get(), worked.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(readback.Get(), 2 * words * 4, worked.Get(), 0, words * 4);
  transition(list.Get(), worked.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  write(8, 108, out);
  CHECK(list->Close());
  CHECK(execute(device.Get(), queue.Get(), list.Get()));

  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  transition(list.Get(), marked.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(readback.Get(), words * 4, marked.Get(), 0, words * 4);
  CHECK(list->Close());
  CHECK(execute(device.Get(), queue.Get(), list.Get()));

  UINT *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  UINT wrong = 0;
  auto check = [&](const char *when, const UINT *values, std::map<UINT, UINT> &expected) {
    for (UINT w = 0; w < words; w++) {
      auto found = expected.find(w);
      UINT value = found == expected.end() ? 0 : found->second;
      if (values[w] != value && !wrong++)
        printf("%s: word %u holds %u, want %u\n", when, w, values[w], value);
    }
  };
  check("after the barrier", got, first);
  check("in the next list", got + words, want);
  std::map<UINT, UINT> dispatched;
  for (UINT w = 0; w < words; w++)
    dispatched[w] = 3000 + w;
  check("the dispatches' buffer", got + 2 * words, dispatched);
  readback->Unmap(0, nullptr);
  expect(!wrong, "%u wrong words", wrong);

  step("markers against copies, predication and placed buffers");
  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  if (orders(device.Get(), queue.Get(), allocator.Get(), list.Get(), rs.Get(), pso.Get(), vs, ps))
    return 1;

  step("the passes of a list with markers and without");
  const std::string front = argc > 1 ? argv[1] : "dxil";
  auto plain_counts = count_encoders(front + " plain");
  auto marked_counts = count_encoders(front + " marked");
  expect(
      plain_counts.render == marked_counts.render && plain_counts.compute == marked_counts.compute,
      "render and compute encoders with markers %u and %u, without markers %u and %u",
      marked_counts.render, marked_counts.compute, plain_counts.render, plain_counts.compute
  );
  return verdict();
}
