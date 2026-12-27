// D3D9 draws, with a GPU timestamp interval and a complete image for every timed frame.
#include "../d3d9/d3d9_frame.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <limits>

using d3d9_test::kSize;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {

enum class Pattern { Interleaved, Grouped, InUse, Ranges, Append, Alternating, Steady };

struct Scene {
  const char *name;
  Pattern pattern;
  D3DPOOL pool;
  const char *description;

  bool sprites() const { return pattern == Pattern::Alternating || pattern == Pattern::Steady; }
};

constexpr Scene scenes[] = {
    {"dynamic", Pattern::Interleaved, D3DPOOL_DEFAULT, "draw a marker between edits to a dynamic mesh"},
    {"dynamic_grouped", Pattern::Grouped, D3DPOOL_DEFAULT, "draw all markers before editing the dynamic mesh"},
    {"managed", Pattern::Interleaved, D3DPOOL_MANAGED, "draw a marker between edits to a managed mesh"},
    {"managed_grouped", Pattern::Grouped, D3DPOOL_MANAGED, "draw all markers before editing the managed mesh"},
    {"dynamic_in_use", Pattern::InUse, D3DPOOL_DEFAULT, "redraw the same dynamic marker slot after each edit"},
    {"managed_in_use", Pattern::InUse, D3DPOOL_MANAGED, "redraw the same managed marker slot after each edit"},
    {"dynamic_ranges", Pattern::Ranges, D3DPOOL_DEFAULT, "draw a new dynamic marker slot after each edit"},
    {"dynamic_append", Pattern::Append, D3DPOOL_DEFAULT, "append the same dynamic ranges with NOOVERWRITE"},
    {"system_ranges", Pattern::Ranges, D3DPOOL_SYSTEMMEM, "draw a new system memory marker slot after each edit"},
    {"system_append", Pattern::Append, D3DPOOL_SYSTEMMEM, "append the same system memory ranges with NOOVERWRITE"},
    {"sprites", Pattern::Alternating, D3DPOOL_DEFAULT, "clip and texture sprites, alternating opaque and translucent"},
    {"sprites_steady", Pattern::Steady, D3DPOOL_DEFAULT, "clip and texture the same sprites, all translucent"},
};

constexpr UINT cells = kSize * kSize;
constexpr DWORD fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
struct Vertex {
  float x, y, z, w;
  DWORD colour;
};

Vertex
corner(UINT cell, UINT x, UINT y, DWORD colour) {
  // D3D9 pixel centres have integer coordinates.
  return {float(cell % kSize + x) - 0.5f, float(cell / kSize + y) - 0.5f, 0.5f, 1, colour};
}

// A layered mesh with small edits scattered through one large allocation. Every layer contributes
// to the additive sum. The two orders submit the same markers, write the same bytes and draw the same mesh.
struct Mesh {
  using Quad = std::array<Vertex, 6>;
  static constexpr UINT edits = 96;
  ComPtr<IDirect3DVertexBuffer9> buffer;
  std::array<UINT, edits> slots{};
  std::array<UINT, cells> changed{};
  UINT layers = 0;

  static Quad quad(UINT slot, DWORD rgb) {
    auto v = [&](UINT x, UINT y) { return corner(slot % cells, x, y, 0xff000000 | rgb); };
    return {v(0, 0), v(1, 0), v(0, 1), v(0, 1), v(1, 0), v(1, 1)};
  }

  static DWORD base(UINT slot) {
    const UINT cell = slot % cells;
    return ((1 + slot / cells) << 16) | ((1 + cell % kSize % 5) << 8) | (1 + cell / kSize % 5);
  }

  static DWORD tint(UINT i, UINT frame) { return (9 + (i + frame * 7) % 63) << 8; }
  static DWORD marker(UINT i, UINT frame) { return ((1 + (i + frame) % 45) << 16) | 0x0a07; }

  int init(IDirect3DDevice9 *device, const Scene &scene) {
    layers = scene.pattern == Pattern::Interleaved || scene.pattern == Pattern::Grouped ? 8 : 1;
    const UINT markers = scene.pattern == Pattern::Ranges || scene.pattern == Pattern::Append ? edits : 1;
    const UINT count = layers * cells;
    const DWORD usage = D3DUSAGE_WRITEONLY | (scene.pool == D3DPOOL_MANAGED ? 0 : D3DUSAGE_DYNAMIC);
    CHECK(device->CreateVertexBuffer(sizeof(Quad) * (count + markers), usage, fvf, scene.pool, &buffer, nullptr));
    void *data;
    CHECK(buffer->Lock(0, 0, &data, 0));
    for (UINT i = 0; i < count; ++i)
      static_cast<Quad *>(data)[i] = quad(i, base(i));
    std::fill_n(static_cast<Quad *>(data) + count, markers, quad(0, 0));
    CHECK(buffer->Unlock());
    changed.fill(edits);
    for (UINT i = 0; i < edits; ++i) {
      // odd stride visits different cells even after wrapping around the power-of-two grid.
      const UINT slot = (i * 7919 + 13 * kSize) % count;
      slots[i] = slot;
      changed[slot % cells] = i;
    }
    CHECK(device->SetFVF(fvf));
    CHECK(device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE));
    CHECK(device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE));
    CHECK(device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE));
    return 0;
  }

  HRESULT update(UINT slot, const Quad &vertices, DWORD flags) {
    void *data;
    const HRESULT hr = buffer->Lock(slot * sizeof(Quad), sizeof(Quad), &data, flags);
    if (FAILED(hr))
      return hr;
    memcpy(data, vertices.data(), sizeof(Quad));
    return buffer->Unlock();
  }

  int draw(IDirect3DDevice9 *device, Pattern pattern, UINT frame) {
    const UINT count = layers * cells;
    CHECK(device->SetStreamSource(0, nullptr, 0, sizeof(Vertex)));
    const DWORD flags = pattern == Pattern::Append ? D3DLOCK_NOOVERWRITE : 0;
    auto mark = [&](UINT i) {
      const auto vertices = quad(i, marker(i, frame));
      return device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, vertices.data(), sizeof(Vertex));
    };
    if (pattern == Pattern::Grouped) {
      for (UINT i = 0; i < edits; ++i)
        CHECK(mark(i));
    }
    for (UINT i = 0; i < edits; ++i) {
      if (pattern == Pattern::Interleaved) {
        CHECK(mark(i));
      } else if (pattern != Pattern::Grouped) {
        // the first ordinary write ends the previous frame's NOOVERWRITE interval.
        const UINT slot = count + (pattern == Pattern::InUse ? 0 : i);
        CHECK(update(slot, quad(i, marker(i, frame)), i ? flags : 0));
        CHECK(device->SetStreamSource(0, buffer.Get(), 0, sizeof(Vertex)));
        CHECK(device->DrawPrimitive(D3DPT_TRIANGLELIST, slot * 6, 2));
      }
      const UINT slot = slots[i];
      CHECK(update(slot, quad(slot, base(slot) + tint(i, frame)), flags));
    }
    CHECK(device->SetStreamSource(0, buffer.Get(), 0, sizeof(Vertex)));
    CHECK(device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, count * 2));
    return 0;
  }

  DWORD expected(UINT cell, UINT frame) const {
    DWORD rgb = (layers * (layers + 1) / 2 << 16) | ((base(cell) & 0xffff) * layers);
    if (changed[cell] != edits)
      rgb += tint(changed[cell], frame);
    if (cell < edits)
      rgb += marker(cell, frame);
    return rgb;
  }
};

struct Sprites {
  struct SpriteVertex {
    Vertex vertex;
    float u, v;
  };
  static constexpr DWORD format = fvf | D3DFVF_TEX1;
  ComPtr<IDirect3DVertexBuffer9> vertices;
  ComPtr<IDirect3DIndexBuffer9> indices;
  ComPtr<IDirect3DTexture9> textures[2];

  // alpha is one third. every channel is divisible by three, so the expected colour is exact.
  static DWORD colour(UINT cell, UINT frame) {
    const UINT i = cell + frame * cells;
    return 0x55000000 | (3 * (1 + i % 85) << 16) | (3 * (1 + i / 85 % 85) << 8) | 3 * (1 + i / (85 * 85) % 85);
  }

  int init(IDirect3DDevice9 *device) {
    constexpr DWORD usage = D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC;
    CHECK(device->CreateVertexBuffer(cells * 4 * sizeof(SpriteVertex), usage, format, D3DPOOL_DEFAULT,
                                     &vertices, nullptr));
    CHECK(device->CreateIndexBuffer(cells * 6 * sizeof(WORD), usage, D3DFMT_INDEX16, D3DPOOL_DEFAULT,
                                    &indices, nullptr));
    for (UINT i = 0; i < 2; ++i) {
      CHECK(device->CreateTexture(1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &textures[i], nullptr));
      D3DLOCKED_RECT map;
      CHECK(textures[i]->LockRect(0, &map, nullptr, 0));
      *static_cast<DWORD *>(map.pBits) = i ? 0xffff00ff : 0xffffffff;
      CHECK(textures[i]->UnlockRect(0));
    }
    CHECK(device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE));
    CHECK(device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE));
    CHECK(device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA));
    CHECK(device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA));
    return 0;
  }

  int draw(IDirect3DDevice9 *device, Pattern pattern, UINT frame) {
    void *data;
    CHECK(vertices->Lock(0, 0, &data, D3DLOCK_DISCARD));
    auto *out = static_cast<SpriteVertex *>(data);
    for (UINT i = 0; i < cells; ++i) {
      const DWORD rgb = colour(i, frame);
      for (UINT y = 0; y < 2; ++y)
        for (UINT x = 0; x < 2; ++x)
          *out++ = {corner(i, 2 * x, y, rgb), float(x), float(y)};
    }
    CHECK(vertices->Unlock());
    CHECK(indices->Lock(0, 0, &data, D3DLOCK_DISCARD));
    auto *index = static_cast<WORD *>(data);
    for (UINT i = 0; i < cells; ++i)
      for (WORD k : {0, 1, 2, 2, 1, 3})
        *index++ = 4 * i + k;
    CHECK(indices->Unlock());
    CHECK(device->SetStreamSource(0, vertices.Get(), 0, sizeof(SpriteVertex)));
    CHECK(device->SetIndices(indices.Get()));
    for (UINT i = 0; i < cells; ++i) {
      const LONG x = i % kSize, y = i / kSize;
      const RECT clip{x, y, x + 1, y + 1};
      CHECK(device->SetRenderState(D3DRS_ALPHABLENDENABLE, pattern == Pattern::Steady || (i & 1)));
      CHECK(device->SetFVF(format));
      CHECK(device->SetScissorRect(&clip));
      CHECK(device->SetTexture(0, textures[(i + frame) % 2].Get()));
      CHECK(device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 4 * i, 4, 6 * i, 2));
    }
    return 0;
  }

  static DWORD expected(UINT cell, Pattern pattern, UINT frame) {
    const DWORD mask = (cell + frame) % 2 ? 0xff00ff : 0xffffff;
    const DWORD rgb = colour(cell, frame) & mask;
    return pattern == Pattern::Alternating && cell % 2 == 0 ? rgb : rgb / 3;
  }
};

double
milliseconds(Clock::time_point from, Clock::time_point to) {
  return std::chrono::duration<double, std::milli>(to - from).count();
}

template <typename T>
HRESULT
wait(IDirect3DQuery9 *query, T &out) {
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  for (;;) {
    const HRESULT hr = query->GetData(&out, sizeof(out), D3DGETDATA_FLUSH);
    if (hr != S_FALSE)
      return hr;
    if (Clock::now() >= deadline)
      return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    SwitchToThread();
  }
}

void
report(const char *metric, std::vector<double> &values) {
  std::sort(values.begin(), values.end());
  auto at = [&](double q) { return values[size_t(q * (values.size() - 1) + 0.5)]; };
  printf("%s median %.3f p95 %.3f ms\n", metric, at(0.5), at(0.95));
}

struct Timer {
  ComPtr<IDirect3DQuery9> done, freq, disjoint, t0, t1;
  Clock::time_point submitted, completed;
  double gpu_ms = 0;

  int init(IDirect3DDevice9 *device) {
    CHECK(device->CreateQuery(D3DQUERYTYPE_EVENT, &done));
    for (auto type : {D3DQUERYTYPE_TIMESTAMP, D3DQUERYTYPE_TIMESTAMPDISJOINT, D3DQUERYTYPE_TIMESTAMPFREQ}) {
      if (device->CreateQuery(type, nullptr) == D3DERR_NOTAVAILABLE)
        return printf("unsupported: D3D9 timestamp query %u\n", unsigned(type)), 77;
    }
    CHECK(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &freq));
    CHECK(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &disjoint));
    CHECK(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &t0));
    CHECK(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &t1));
    return 0;
  }

  int start() {
    CHECK(freq->Issue(D3DISSUE_END));
    CHECK(disjoint->Issue(D3DISSUE_BEGIN));
    CHECK(t0->Issue(D3DISSUE_END));
    return 0;
  }

  int finish(UINT i) {
    CHECK(t1->Issue(D3DISSUE_END));
    CHECK(disjoint->Issue(D3DISSUE_END));
    CHECK(done->Issue(D3DISSUE_END));
    submitted = Clock::now();
    BOOL ready = FALSE, invalid = TRUE;
    CHECK(wait(done.Get(), ready));
    completed = Clock::now();
    UINT64 hz = 0, a = 0, b = 0;
    CHECK(wait(freq.Get(), hz));
    CHECK(wait(disjoint.Get(), invalid));
    CHECK(wait(t0.Get(), a));
    CHECK(wait(t1.Get(), b));
    if (!ready || invalid || !hz || a >= b)
      return printf("failed: incomplete or disjoint GPU interval at frame %u\n", i), 1;
    gpu_ms = 1000. * (b - a) / hz;
    return 0;
  }
};

int
verify(IDirect3DDevice9 *device, const std::vector<ComPtr<IDirect3DSurface9>> &images,
       UINT warmup, const Scene &scene, const Mesh &mesh) {
  ComPtr<IDirect3DSurface9> staging;
  CHECK(device->CreateOffscreenPlainSurface(kSize, kSize, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &staging, nullptr));
  UINT64 checked = 0;
  for (UINT i = 0; i < images.size(); ++i) {
    CHECK(device->GetRenderTargetData(images[i].Get(), staging.Get()));
    D3DLOCKED_RECT map;
    CHECK(staging->LockRect(&map, nullptr, D3DLOCK_READONLY));
    for (UINT cell = 0; cell < cells; ++cell) {
      const auto *row = static_cast<const BYTE *>(map.pBits) + (cell / kSize) * map.Pitch;
      const DWORD actual = reinterpret_cast<const DWORD *>(row)[cell % kSize] & 0x00ffffff;
      const DWORD wanted = scene.sprites() ? Sprites::expected(cell, scene.pattern, i + warmup)
                                          : mesh.expected(cell, i + warmup);
      if (actual != wanted) {
        printf("wrong: frame %u cell %u has %06lx, expected %06lx\n", i, cell, actual, wanted);
        CHECK(staging->UnlockRect());
        return 1;
      }
      ++checked;
    }
    CHECK(staging->UnlockRect());
  }
  printf("checked %llu pixels, %u per frame\n", checked, cells);
  return 0;
}

int
measure(const Scene &scene, UINT frames, UINT warmup) {
  d3d9_test::Frame window;
  if (!window.create("d3d9_perf_probe"))
    return printf("failed: creating the D3D9 device\n"), 1;
  auto *device = window.device();
  CHECK(device->SetRenderState(D3DRS_ZENABLE, FALSE));
  CHECK(device->SetRenderState(D3DRS_LIGHTING, FALSE));
  CHECK(device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE));

  Timer timer;
  if (int status = timer.init(device))
    return status;

  Mesh mesh;
  Sprites sprites;
  const bool ui = scene.sprites();
  if (ui ? sprites.init(device) : mesh.init(device, scene))
    return 1;

  // keep every image until the last event. readback between frames would dominate the smaller scenes.
  std::vector<ComPtr<IDirect3DSurface9>> images;
  for (UINT i = 0; i < frames; ++i) {
    ComPtr<IDirect3DSurface9> image;
    CHECK(device->CreateRenderTarget(kSize, kSize, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &image, nullptr));
    images.push_back(std::move(image));
  }
  std::vector<double> api(frames), frame(frames), gpu(frames);
  Clock::time_point begin;
  double first = 0;
  UINT samples = 0;
  for (UINT i = 0; i < warmup + frames; ++i) {
    const auto start = Clock::now();
    if (i == warmup)
      begin = start;
    CHECK(device->SetRenderTarget(0, images[i < warmup ? 0 : i - warmup].Get()));
    if (timer.start())
      return 1;
    if (ui) {
      const RECT full{0, 0, kSize, kSize};
      CHECK(device->SetScissorRect(&full));
    }
    CHECK(device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1, 0));
    CHECK(device->BeginScene());
    if (ui ? sprites.draw(device, scene.pattern, i) : mesh.draw(device, scene.pattern, i))
      return 1;
    CHECK(device->EndScene());
    if (timer.finish(i))
      return 1;
    if (!i)
      first = milliseconds(start, timer.completed);
    if (i >= warmup) {
      api[samples] = milliseconds(start, timer.submitted);
      frame[samples] = milliseconds(start, timer.completed);
      gpu[samples++] = timer.gpu_ms;
    }
  }

  if (verify(device, images, warmup, scene, mesh))
    return 1;
  printf("scene %s\n", scene.name);
  printf("gpu samples %u\n", samples);
  report("api", api);
  report("frame", frame);
  report("gpu", gpu);
  printf("first %.3f ms\n", first);
  printf("completed %.3f ms\n", milliseconds(begin, timer.completed));
  printf("D3D9_PERF_PROBE_OK %s\n", scene.name);
  return 0;
}

} // namespace

int
main(int argc, char **argv) {
  if (argc < 2 || !strcmp(argv[1], "list")) {
    puts("D3D9");
    for (const auto &scene : scenes)
      printf("%s: %s\n", scene.name, scene.description);
    return 0;
  }
  auto count = [](const char *arg, UINT &value) {
    auto end = arg + strlen(arg);
    auto result = std::from_chars(arg, end, value);
    return result.ec == std::errc{} && result.ptr == end;
  };
  UINT frames = 200, warmup = 30;
  if (argc > 4 || (argc > 2 && !count(argv[2], frames)) || (argc > 3 && !count(argv[3], warmup)) || !frames ||
      warmup > std::numeric_limits<UINT>::max() - frames)
    return printf("failed: invalid frame count or warmup\n"), 1;
  for (const auto &scene : scenes)
    if (!strcmp(scene.name, argv[1]))
      return measure(scene, frames, warmup);
  return printf("failed: no scene %s\n", argv[1]), 1;
}
