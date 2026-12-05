// contract: splitting a Metal 4 render pass across suspending/resuming encoders produces the same pixels as an unsplit
// pass when render state is set before the split point (PSO, DSSO and stencil refs, rasterizer, viewports, scissors,
// blend color, depth bounds, per-stage buffers and non-zero offsets, and sparse buffer mappings).
#include "d3d12_test.hpp"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

static const char hlsl[] = R"hlsl(
cbuffer VsConst : register(b0) { float4 vs_tint; };
cbuffer PsConst : register(b1) { float4 ps_tint; };
cbuffer SharedConst : register(b2) { float4 shared_tint; };
ByteAddressBuffer sparse_buf : register(t0);

struct VsIn {
  float3 pos : POSITION;
  float4 col : COLOR;
};

struct VsOut {
  float4 pos : SV_Position;
  float4 col : COLOR;
};

VsOut vs_main(VsIn input) {
  VsOut o;
  o.pos = float4(input.pos, 1.0f);
  o.col = input.col + vs_tint + shared_tint;
  return o;
}

float4 ps_main(VsOut input) : SV_Target {
  // tile 0 is mapped and holds data; tile 1 is not mapped, which only the sparse buffers' mappings tell
  uint status = 0, status1 = 0;
  uint4 raw = sparse_buf.Load4(0, status);
  sparse_buf.Load4(65536, status1);
  float4 sp = CheckAccessFullyMapped(status) ? asfloat(raw) : float4(0.0f, 0.0f, 0.0f, 0.0f);
  if (!CheckAccessFullyMapped(status1))
    sp += float4(0.1f, 0.1f, 0.1f, 0.0f);
  return saturate(input.col + ps_tint + shared_tint * 0.5f + sp);
}
)hlsl";

struct Vertex {
  float x, y, z;
  float r, g, b, a;
};

static int
render_scene(const char *front_end_arg, const char *out_path) {
  Compiler compiler;
  char *argv_fake[] = {const_cast<char *>("d3d12_parallel_render"), const_cast<char *>(front_end_arg)};
  if (!front_end(2, argv_fake, compiler)) {
    printf("skipped: shader compiler missing\n");
    return 77;
  }

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));

  D3D12_FEATURE_DATA_D3D12_OPTIONS2 opts2 = {};
  const bool has_db = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &opts2, sizeof(opts2))) &&
                      opts2.DepthBoundsTestSupported;

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  ComPtr<ID3D12GraphicsCommandList1> list1;
  list.As(&list1);

  const auto vs_code = compiler.compile(hlsl, "vs_main", "vs");
  const auto ps_code = compiler.compile(hlsl, "ps_main", "ps");
  if (!expect(!vs_code.empty() && !ps_code.empty(), "shaders compiled"))
    return 1;

  D3D12_DESCRIPTOR_RANGE srv_range = {};
  srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  srv_range.NumDescriptors = 1;
  srv_range.BaseShaderRegister = 0;

  D3D12_ROOT_PARAMETER params[4] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  params[0].Descriptor = {0, 0};
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  params[1].Descriptor = {1, 0};
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  params[2].Descriptor = {2, 0};
  params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

  params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[3].DescriptorTable = {1, &srv_range};
  params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

  D3D12_ROOT_SIGNATURE_DESC rs_desc = {4, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
  auto rs = root_signature(device.Get(), rs_desc);
  if (!expect(rs != nullptr, "root signature created"))
    return 1;

  D3D12_INPUT_ELEMENT_DESC layout[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
  };

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {};
  pso_desc.pRootSignature = rs.Get();
  pso_desc.VS = bytecode(vs_code);
  pso_desc.PS = bytecode(ps_code);
  pso_desc.InputLayout = {layout, 2};
  pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pso_desc.NumRenderTargets = 1;
  pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pso_desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
  pso_desc.SampleDesc = {1, 0};
  pso_desc.SampleMask = UINT_MAX;

  pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
  pso_desc.RasterizerState.FrontCounterClockwise = TRUE;
  pso_desc.RasterizerState.DepthClipEnable = TRUE;

  pso_desc.BlendState.RenderTarget[0].BlendEnable = TRUE;
  pso_desc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_BLEND_FACTOR;
  pso_desc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
  pso_desc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
  pso_desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
  pso_desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
  pso_desc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
  pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

  pso_desc.DepthStencilState.DepthEnable = TRUE;
  pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  pso_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  pso_desc.DepthStencilState.StencilEnable = TRUE;
  pso_desc.DepthStencilState.StencilReadMask = 0xFF;
  pso_desc.DepthStencilState.StencilWriteMask = 0x00;
  pso_desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                          D3D12_COMPARISON_FUNC_EQUAL};
  pso_desc.DepthStencilState.BackFace = pso_desc.DepthStencilState.FrontFace;

  ComPtr<ID3D12PipelineState> pso;
  if (has_db && list1) {
    ComPtr<ID3D12Device2> dev2;
    if (SUCCEEDED(device.As(&dev2))) {
      struct alignas(void *) SubRS { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE; ID3D12RootSignature *v; };
      struct alignas(void *) SubBC { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; D3D12_SHADER_BYTECODE v; };
      struct alignas(void *) SubIL { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT; D3D12_INPUT_LAYOUT_DESC v; };
      struct alignas(void *) SubTopo { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY; D3D12_PRIMITIVE_TOPOLOGY_TYPE v; };
      struct alignas(void *) SubRT { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS; D3D12_RT_FORMAT_ARRAY v; };
      struct alignas(void *) SubFmt { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT; DXGI_FORMAT v; };
      struct alignas(void *) SubRast { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER; D3D12_RASTERIZER_DESC v; };
      struct alignas(void *) SubBlend { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND; D3D12_BLEND_DESC v; };
      struct alignas(void *) SubDS1 { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1; D3D12_DEPTH_STENCIL_DESC1 v; };
      struct {
        SubRS rs;
        SubBC vs;
        SubBC ps;
        SubIL il;
        SubTopo topo;
        SubRT rt;
        SubFmt dsf;
        SubRast rast;
        SubBlend blend;
        SubDS1 ds;
      } stream = {};
      stream.rs.v = rs.Get();
      stream.vs = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, pso_desc.VS};
      stream.ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, pso_desc.PS};
      stream.il.v = pso_desc.InputLayout;
      stream.topo.v = pso_desc.PrimitiveTopologyType;
      stream.rt.v = {{DXGI_FORMAT_R8G8B8A8_UNORM}, 1};
      stream.dsf.v = DXGI_FORMAT_D24_UNORM_S8_UINT;
      stream.rast.v = pso_desc.RasterizerState;
      stream.blend.v = pso_desc.BlendState;
      stream.ds.v = {
          TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS,
          TRUE, 0xFF, 0x00,
          pso_desc.DepthStencilState.FrontFace, pso_desc.DepthStencilState.BackFace,
          TRUE /* DepthBoundsTestEnable */
      };
      D3D12_PIPELINE_STATE_STREAM_DESC sdesc = {sizeof(stream), &stream};
      CHECK(dev2->CreatePipelineState(&sdesc, IID_PPV_ARGS(&pso)));
    }
  }
  if (!pso)
    CHECK(device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

  const UINT W = 64, H = 64;
  D3D12_HEAP_PROPERTIES def_heap = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rt_desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                                 {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  D3D12_CLEAR_VALUE rt_clear = {DXGI_FORMAT_R8G8B8A8_UNORM, {0.1f, 0.2f, 0.3f, 1.0f}};
  ComPtr<ID3D12Resource> rt;
  CHECK(device->CreateCommittedResource(&def_heap, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        &rt_clear, IID_PPV_ARGS(&rt)));

  D3D12_RESOURCE_DESC ds_desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT,
                                 {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
  D3D12_CLEAR_VALUE ds_clear = {DXGI_FORMAT_D24_UNORM_S8_UINT};
  ds_clear.DepthStencil = {0.5f, 0x5A};
  ComPtr<ID3D12Resource> ds;
  CHECK(device->CreateCommittedResource(&def_heap, D3D12_HEAP_FLAG_NONE, &ds_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                        &ds_clear, IID_PPV_ARGS(&ds)));

  D3D12_DESCRIPTOR_HEAP_DESC rtv_hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  CHECK(device->CreateDescriptorHeap(&rtv_hd, IID_PPV_ARGS(&rtv_heap)));
  device->CreateRenderTargetView(rt.Get(), nullptr, rtv_heap->GetCPUDescriptorHandleForHeapStart());

  D3D12_DESCRIPTOR_HEAP_DESC dsv_hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ComPtr<ID3D12DescriptorHeap> dsv_heap;
  CHECK(device->CreateDescriptorHeap(&dsv_hd, IID_PPV_ARGS(&dsv_heap)));
  device->CreateDepthStencilView(ds.Get(), nullptr, dsv_heap->GetCPUDescriptorHandleForHeapStart());

  // sparse buffer of two tiles: tile 0 mapped to a heap containing {0.25f, 0.25f, 0.25f, 1.0f}, tile 1 not mapped
  const UINT tile_bytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
  D3D12_RESOURCE_DESC sp_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 2 * tile_bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                 {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  D3D12_HEAP_DESC sp_heap_desc = {tile_bytes, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  ComPtr<ID3D12Heap> sp_heap;
  ComPtr<ID3D12Resource> sparse;
  CHECK(device->CreateHeap(&sp_heap_desc, IID_PPV_ARGS(&sp_heap)));
  CHECK(device->CreateReservedResource(&sp_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&sparse)));

  D3D12_TILED_RESOURCE_COORDINATE coord = {0, 0, 0, 0};
  D3D12_TILE_REGION_SIZE region = {1, FALSE, 0, 0, 0};
  D3D12_TILE_RANGE_FLAGS range_flag = D3D12_TILE_RANGE_FLAG_NONE;
  UINT heap_offset = 0, tile_count = 1;
  queue->UpdateTileMappings(sparse.Get(), 1, &coord, &region, sp_heap.Get(), 1, &range_flag, &heap_offset, &tile_count,
                            D3D12_TILE_MAPPING_FLAG_NONE);

  auto sp_upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  float *sp_ptr = nullptr;
  CHECK(sp_upload->Map(0, nullptr, reinterpret_cast<void **>(&sp_ptr)));
  sp_ptr[0] = 0.25f;
  sp_ptr[1] = 0.25f;
  sp_ptr[2] = 0.25f;
  sp_ptr[3] = 1.0f;
  sp_upload->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC srv_hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> srv_heap;
  CHECK(device->CreateDescriptorHeap(&srv_hd, IID_PPV_ARGS(&srv_heap)));
  D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
  srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
  srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv_desc.Buffer = {0, 2 * tile_bytes / 4, 0, D3D12_BUFFER_SRV_FLAG_RAW};
  device->CreateShaderResourceView(sparse.Get(), &srv_desc, srv_heap->GetCPUDescriptorHandleForHeapStart());

  // Constant buffer with distinct data at offsets 256 (VS), 512 (PS), 768 (shared); offset 0 is all zeros
  auto cb = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 1024, D3D12_RESOURCE_STATE_GENERIC_READ);
  char *cb_ptr = nullptr;
  CHECK(cb->Map(0, nullptr, reinterpret_cast<void **>(&cb_ptr)));
  memset(cb_ptr, 0, 1024);
  float vs_c[4] = {0.4f, 0.0f, 0.0f, 0.0f};
  float ps_c[4] = {0.0f, 0.4f, 0.0f, 0.0f};
  float sh_c[4] = {0.0f, 0.0f, 0.4f, 0.0f};
  memcpy(cb_ptr + 256, vs_c, sizeof(vs_c));
  memcpy(cb_ptr + 512, ps_c, sizeof(ps_c));
  memcpy(cb_ptr + 768, sh_c, sizeof(sh_c));
  cb->Unmap(0, nullptr);

  // Vertex buffer: offset 0 is degenerate zeros; offset 256 holds 5 draws (30 vertices)
  // Note: CCW in NDC (x right, y up) has positive signed area; CW is back-facing and culled.
  auto make_ccw_quad = [](float x0, float y0, float x1, float y1, float z, float r, float g, float b, Vertex *out) {
    out[0] = {x0, y0, z, r, g, b, 1.0f};
    out[1] = {x1, y0, z, r, g, b, 1.0f};
    out[2] = {x1, y1, z, r, g, b, 1.0f};
    out[3] = {x0, y0, z, r, g, b, 1.0f};
    out[4] = {x1, y1, z, r, g, b, 1.0f};
    out[5] = {x0, y1, z, r, g, b, 1.0f};
  };
  auto make_cw_quad = [](float x0, float y0, float x1, float y1, float z, float r, float g, float b, Vertex *out) {
    out[0] = {x0, y0, z, r, g, b, 1.0f};
    out[1] = {x1, y1, z, r, g, b, 1.0f};
    out[2] = {x1, y0, z, r, g, b, 1.0f};
    out[3] = {x0, y0, z, r, g, b, 1.0f};
    out[4] = {x0, y1, z, r, g, b, 1.0f};
    out[5] = {x1, y1, z, r, g, b, 1.0f};
  };

  auto vb = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
  char *vb_ptr = nullptr;
  CHECK(vb->Map(0, nullptr, reinterpret_cast<void **>(&vb_ptr)));
  memset(vb_ptr, 0, 4096);
  Vertex *v = reinterpret_cast<Vertex *>(vb_ptr + 256);
  // four strips of the viewport, A to D from the left. each rejected draw is rejected by one state alone, which a part
  // after the split has only from the replay; the drawn one is last, so it is in the last part however many there are
  // draw 0: strip C at z=0.3, drawn (the cleared depth 0.5 is in bounds [0.4, 0.6]); leaves depth 0.3 there
  make_ccw_quad(0.0f, -1.0f, 0.5f, 1.0f, 0.3f, 0.05f, 0.1f, 0.15f, v + 0);
  // draw 1: strip B, back-facing red: culled, and nothing else rejects it
  make_cw_quad(-0.5f, -1.0f, 0.0f, 1.0f, 0.3f, 1.0f, 0.0f, 0.0f, v + 6);
  // draw 2: strip C at z=0.1, green: passes the depth test, rejected by the depth bounds alone (stored 0.3)
  make_ccw_quad(0.0f, -1.0f, 0.5f, 1.0f, 0.1f, 0.0f, 1.0f, 0.0f, v + 12);
  // draw 3: strip D at z=0.9, blue: rejected by the depth test alone (stored 0.5, in bounds)
  make_ccw_quad(0.5f, -1.0f, 1.0f, 1.0f, 0.9f, 0.0f, 0.0f, 1.0f, v + 18);
  // draw 4: strip A at z=0.3, drawn
  make_ccw_quad(-1.0f, -1.0f, -0.5f, 1.0f, 0.3f, 0.05f, 0.1f, 0.15f, v + 24);
  vb->Unmap(0, nullptr);

  // Copy sparse tile data and transition sparse buffer to SRV
  list->CopyBufferRegion(sparse.Get(), 0, sp_upload.Get(), 0, 16);
  transition(list.Get(), sparse.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

  auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  auto dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
  const float clear_col[4] = {0.1f, 0.2f, 0.3f, 1.0f};
  list->ClearRenderTargetView(rtv, clear_col, 0, nullptr);
  list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.5f, 0x5A, 0, nullptr);

  // Set ALL render state BEFORE draw 0 (before the first split boundary)
  list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
  list->SetGraphicsRootSignature(rs.Get());
  ID3D12DescriptorHeap *heaps[] = {srv_heap.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256);
  list->SetGraphicsRootConstantBufferView(1, cb->GetGPUVirtualAddress() + 512);
  list->SetGraphicsRootConstantBufferView(2, cb->GetGPUVirtualAddress() + 768);
  list->SetGraphicsRootDescriptorTable(3, srv_heap->GetGPUDescriptorHandleForHeapStart());
  list->SetPipelineState(pso.Get());

  D3D12_VIEWPORT vp = {8.0f, 8.0f, 48.0f, 48.0f, 0.0f, 1.0f};
  D3D12_RECT sc = {12, 12, 52, 52};
  list->RSSetViewports(1, &vp);
  list->RSSetScissorRects(1, &sc);
  const float blend_factor[4] = {0.8f, 0.6f, 0.4f, 1.0f};
  list->OMSetBlendFactor(blend_factor);
  list->OMSetStencilRef(0x5A);
  if (has_db && list1)
    list1->OMSetDepthBounds(0.4f, 0.6f);

  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress() + 256, 30 * sizeof(Vertex), sizeof(Vertex)};
  list->IASetVertexBuffers(0, 1, &vbv);

  // 5 draws in one render pass: with MULLION_TEST_PARALLEL_RENDER_THRESHOLD=2, splits across multiple chunks
  for (UINT i = 0; i < 5; i++)
    list->DrawInstanced(6, 1, i * 6, 0);

  // Readback
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total_bytes = 0;
  device->GetCopyableFootprints(&rt_desc, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total_bytes, D3D12_RESOURCE_STATE_COPY_DEST);

  transition(list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION src_loc = {rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dst_loc = {readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dst_loc.PlacedFootprint = fp;
  list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
  CHECK(list->Close());

  ID3D12CommandList *lists[] = {list.Get()};
  queue->ExecuteCommandLists(1, lists);

  ComPtr<ID3D12Fence> fence;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  CHECK(queue->Signal(fence.Get(), 1));
  HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  CHECK(fence->SetEventOnCompletion(1, ev));
  WaitForSingleObject(ev, INFINITE);
  CloseHandle(ev);

  const uint8_t *mapped = nullptr;
  CHECK(readback->Map(0, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&mapped))));
  std::vector<uint8_t> pixels(W * H * 4);
  for (UINT y = 0; y < H; y++)
    memcpy(pixels.data() + y * W * 4, mapped + y * fp.Footprint.RowPitch, W * 4);
  readback->Unmap(0, nullptr);

  FILE *f = fopen(out_path, "wb");
  if (!expect(f != nullptr, "opened pixel output file %s", out_path))
    return 1;
  fwrite(pixels.data(), 1, pixels.size(), f);
  fclose(f);
  return 0;
}

int
main(int argc, char **argv) {
  const char *fe = argc > 1 ? argv[1] : "dxil";
  if (argc >= 4 && !strcmp(argv[2], "child"))
    return render_scene(fe, argv[3]);

  auto spawn = reinterpret_cast<LONG(WINAPI *)(char *const *, int)>(
      GetProcAddress(GetModuleHandleA("ntdll.dll"), "__wine_unix_spawnvp")
  );
  auto unix_name = reinterpret_cast<char *(__cdecl *)(const WCHAR *)>(
      GetProcAddress(GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name")
  );
  std::wstring loader(GetEnvironmentVariableW(L"WINELOADER", nullptr, 0), L'\0');
  if (!expect(spawn && unix_name && !loader.empty() &&
                  GetEnvironmentVariableW(L"WINELOADER", loader.data(), loader.size()),
              "Wine's loader or Unix process launch is unavailable"))
    return verdict();
  if (loader.starts_with(L"\\??\\"))
    loader.replace(0, std::size(L"\\??\\") - 1, L"\\\\?\\");
  auto loader_path = unix_name(loader.c_str());
  if (!expect(loader_path != nullptr, "the loader's Unix path is unavailable"))
    return verdict();
  char exe[MAX_PATH];
  const auto length = GetModuleFileNameA(nullptr, exe, sizeof(exe));
  if (!expect(length && length < sizeof(exe), "the executable's path is unavailable")) {
    HeapFree(GetProcessHeap(), 0, loader_path);
    return verdict();
  }

  char temp_root[MAX_PATH], temp_dir[MAX_PATH];
  if (!expect(GetTempPathA(sizeof(temp_root), temp_root) &&
                  temporary_directory(temp_root, "prn", temp_dir),
              "created temporary directory")) {
    HeapFree(GetProcessHeap(), 0, loader_path);
    return verdict();
  }
  const std::string unsplit_path = std::string(temp_dir) + "\\unsplit.bin";
  const std::string split_path = std::string(temp_dir) + "\\split.bin";

  step("unsplit render pass (MULLION_D3D12_PARALLEL_RENDER=0)");
  const char *args_unsplit[] = {"env", "MULLION_D3D12_PARALLEL_RENDER=0", loader_path, exe, fe, "child",
                                unsplit_path.c_str(), nullptr};
  LONG st0 = spawn(const_cast<char *const *>(args_unsplit), TRUE);
  if (st0 == 77) {
    HeapFree(GetProcessHeap(), 0, loader_path);
    return 77;
  }
  expect(st0 == 0, "unsplit child exited with %ld", st0);

  step("split render pass (MULLION_D3D12_PARALLEL_RENDER=1, threshold=2)");
  const char *args_split[] = {"env", "MULLION_D3D12_PARALLEL_RENDER=1", "MULLION_TEST_PARALLEL_RENDER_THRESHOLD=2",
                              loader_path, exe, fe, "child", split_path.c_str(), nullptr};
  LONG st1 = spawn(const_cast<char *const *>(args_split), TRUE);
  HeapFree(GetProcessHeap(), 0, loader_path);
  expect(st1 == 0, "split child exited with %ld", st1);

  if (st0 == 0 && st1 == 0) {
    auto load = [](const std::string &path) {
      std::vector<uint8_t> data;
      if (FILE *f = fopen(path.c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0) {
          data.resize((size_t)sz);
          fread(data.data(), 1, (size_t)sz, f);
        }
        fclose(f);
      }
      return data;
    };
    auto a = load(unsplit_path);
    auto b = load(split_path);
    const UINT W = 64, H = 64;
    expect(a.size() == W * H * 4 && b.size() == W * H * 4, "read %zu and %zu pixel bytes", a.size(), b.size());
    if (a.size() == W * H * 4 && b.size() == W * H * 4) {
      // the unsplit frame against the specification, so a frame both ways get wrong cannot pass
      auto px = [&](const std::vector<uint8_t> &img, UINT x, UINT y, UINT c) { return img[(y * W + x) * 4 + c]; };
      auto color_at = [&](UINT x, UINT y, int r, int g, int b, const char *what) {
        expect(std::abs((int)px(a, x, y, 0) - r) <= 3 && std::abs((int)px(a, x, y, 1) - g) <= 3 &&
                   std::abs((int)px(a, x, y, 2) - b) <= 3,
               "%s (%u,%u) is (%d,%d,%d): (%u,%u,%u)", what, x, y, r, g, b, px(a, x, y, 0), px(a, x, y, 1),
               px(a, x, y, 2));
      };
      // drawn: col(0.05,0.1,0.15) + vs(0.4,0,0) + ps(0,0.4,0) + shared(0,0,0.4+0.2) + tile 0 (0.25,0.25,0.25) + tile
      // 1 unmapped (0.1,0.1,0.1) = (0.80,0.85,1.10), saturated, times the blend factor (0.8,0.6,0.4) = (0.64,0.51,0.40)
      color_at(16, 32, 163, 130, 102, "strip A, drawn last");
      color_at(38, 32, 163, 130, 102, "strip C, drawn first, the depth bounds rejecting the second");
      color_at(26, 32, 26, 51, 77, "strip B, culled");
      color_at(48, 32, 26, 51, 77, "strip D, failing the depth test");
      color_at(9, 9, 26, 51, 77, "outside the scissor rectangle");

      UINT diffs = 0;
      UINT first_x = 0, first_y = 0;
      for (UINT y = 0; y < H; y++) {
        for (UINT x = 0; x < W; x++) {
          const size_t off = (y * W + x) * 4;
          if (memcmp(&a[off], &b[off], 4) != 0) {
            if (!diffs) {
              first_x = x;
              first_y = y;
            }
            diffs++;
          }
        }
      }
      if (diffs) {
        const size_t off = (first_y * W + first_x) * 4;
        expect(false, "split vs unsplit differed at %u pixels, first at (%u,%u): unsplit=(%u,%u,%u,%u) split=(%u,%u,%u,%u)",
               diffs, first_x, first_y, a[off], a[off + 1], a[off + 2], a[off + 3],
               b[off], b[off + 1], b[off + 2], b[off + 3]);
      } else {
        expect(true, "split and unsplit pixels match identically (%u x %u)", W, H);
      }
    }
  }
  DeleteFileA(unsplit_path.c_str());
  DeleteFileA(split_path.c_str());
  RemoveDirectoryA(temp_dir);
  return verdict();
}
