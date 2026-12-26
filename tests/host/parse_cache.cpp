// contract: ShaderParseCache retains recently initialized SM50 shader handles within a byte budget so sequential
// SM50Initialize calls for the same bytecode share one parse (0a878363), while evicting the least recently used idle
// parses once the budget is exceeded and freeing every held handle when cleared or destroyed.
#include "d3d12_shader_parse_cache.hpp"
#include <array>
#include <barrier>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

static void
put(std::string &bytes, uint32_t value) {
  bytes.append(reinterpret_cast<const char *>(&value), sizeof(value));
}

// Builds a minimal valid DXBC pixel shader container with `nop_count` extra nop instructions in SHEX (plus unique PRIV
// bytes so each seed produces a distinct bytecode key).
static std::string
make_container(uint32_t nop_count, uint8_t seed, size_t private_bytes = 64) {
  std::vector<std::string> parts;
  for (const char *sig : {"ISGN", "OSGN"}) {
    std::string part(sig, 4);
    put(part, 8), put(part, 0), put(part, 8);
    parts.push_back(part);
  }
  std::string shex("SHEX", 4);
  uint32_t words = 3 + nop_count;
  put(shex, words * 4);
  put(shex, 0x00000050); // ps_5_0
  put(shex, words);
  for (uint32_t i = 0; i < nop_count; i++)
    put(shex, 0x0100003a); // D3D10_SB_OPCODE_NOP (length 1)
  put(shex, 0x0100003e);   // D3D10_SB_OPCODE_RET (length 1)
  parts.push_back(shex);

  std::string priv("PRIV", 4);
  put(priv, uint32_t(private_bytes));
  for (size_t i = 0; i < private_bytes; i++)
    priv.push_back(char(uint8_t(seed + i * 131)));
  parts.push_back(priv);

  std::string bytes("DXBC", 4);
  bytes.append(16, '\0');
  put(bytes, 1);
  size_t header = bytes.size() + 8 + 4 * parts.size(), size = header;
  for (auto &part : parts)
    size += part.size();
  put(bytes, uint32_t(size)), put(bytes, uint32_t(parts.size()));
  for (size_t at = header; auto &part : parts)
    put(bytes, uint32_t(at)), at += part.size();
  for (auto &part : parts)
    bytes += part;
  return bytes;
}

static mullion::Sha1Digest
digest_of(const std::string &bytes) {
  return mullion::Sha1HashState::compute(bytes.data(), bytes.size());
}

static sm50_shader_t
init_shader(const std::string &bytes) {
  sm50_shader_t shader = nullptr;
  MTL_SHADER_REFLECTION refl{};
  sm50_error_t error = nullptr;
  if (SM50Initialize(bytes.data(), bytes.size(), &shader, &refl, &error)) {
    if (error)
      SM50FreeError(error);
    return nullptr;
  }
  return shader;
}

int
main() {
  unsigned wrong = 0;
  auto expect = [&](bool cond, const char *what) {
    if (!cond) {
      printf("wrong: %s\n", what);
      wrong++;
    }
  };

  // 1. Estimated byte size ignores PRIV chunks and scales SHEX by 16x.
  auto small_priv = make_container(10, 1, 16);
  auto huge_priv = make_container(10, 2, 1 << 20);
  size_t est_small = mullion::ShaderParseEstimatedBytes(small_priv.data(), small_priv.size());
  size_t est_huge = mullion::ShaderParseEstimatedBytes(huge_priv.data(), huge_priv.size());
  expect(est_small == est_huge && est_small == (3 + 10) * 4 * 16, "ShaderParseEstimatedBytes did not ignore PRIV chunk");
  // Do not charge a partial container as a valid code chunk. A header can still be intact when the
  // byte stream was truncated after the last executable instruction.
  expect(mullion::ShaderParseEstimatedBytes(small_priv.data(), small_priv.size() - 1) == small_priv.size() - 1,
         "estimated an incomplete container as a complete shader");
  auto mixed = huge_priv;
  mixed.replace(mixed.find("PRIV"), 4, "DXIL");
  expect(mullion::ShaderParseEstimatedBytes(mixed.data(), mixed.size()) == (1u << 20),
         "estimated the smaller SHEX instead of the selected DXIL");
  mixed.replace(mixed.find("SHEX"), 4, "SHDR");
  mixed.replace(mixed.find("DXIL"), 4, "SHEX");
  expect(mullion::ShaderParseEstimatedBytes(mixed.data(), mixed.size()) == (16u << 20),
         "estimated SHDR instead of the selected SHEX");

  // 2. Sequential reuse hits the cached handle without re-parsing; LRU eviction drops oldest entry.
  // Each shader with 10 nops has est_small = 416 bytes; budget = 2 * est_small holds at most 2 entries.
  {
    mullion::ShaderParseCache cache(2 * est_small);
    auto a = make_container(10, 10);
    auto b = make_container(10, 11);
    auto c = make_container(10, 12);

    auto sa1 = init_shader(a);
    expect(sa1 != nullptr, "init A failed");
    cache.Retain(digest_of(a), est_small, sa1);
    expect(cache.Count() == 1 && cache.Bytes() == est_small, "cache did not retain A");

    // Sequential lookup for A must return the exact same sm50_shader_t pointer (0a878363 hit).
    auto sa2 = init_shader(a);
    expect(sa2 == sa1, "sequential lookup of A missed cached parse");
    // Retaining duplicate A refreshes LRU without leaking a reference or growing Count/Bytes.
    cache.Retain(digest_of(a), est_small, sa2);
    expect(cache.Count() == 1 && cache.Bytes() == est_small, "duplicate retain grew cache");

    auto sb1 = init_shader(b);
    expect(sb1 != nullptr, "init B failed");
    cache.Retain(digest_of(b), est_small, sb1);
    expect(cache.Count() == 2 && cache.Bytes() == 2 * est_small, "cache did not hold A and B");

    // Touch A so B becomes least recently used, then insert C -> B is evicted, A and C remain hot.
    auto sa3 = init_shader(a);
    expect(sa3 == sa1, "A was not hot before touching");
    cache.Retain(digest_of(a), est_small, sa3);

    auto sc1 = init_shader(c);
    expect(sc1 != nullptr, "init C failed");
    cache.Retain(digest_of(c), est_small, sc1);
    expect(cache.Count() == 2 && cache.Bytes() == 2 * est_small, "cache exceeded budget after inserting C");

    // A and C must still hit; B was evicted.
    auto sa4 = init_shader(a);
    auto sc2 = init_shader(c);
    expect(sa4 == sa1, "MRU shader A was wrongly evicted");
    expect(sc2 == sc1, "newly inserted shader C missed cache");
    if (sa4)
      SM50Destroy(sa4);
    if (sc2)
      SM50Destroy(sc2);

    // Oversized shader is destroyed immediately without evicting cached entries.
    auto giant = make_container(200, 13);
    size_t est_giant = mullion::ShaderParseEstimatedBytes(giant.data(), giant.size());
    auto sg = init_shader(giant);
    expect(sg != nullptr && est_giant > 2 * est_small, "giant shader setup failed");
    cache.Retain(digest_of(giant), est_giant, sg);
    expect(cache.Count() == 2 && cache.Bytes() == 2 * est_small, "oversized shader disturbed cache");

    // 3. Concurrent Retain + SM50Initialize across 8 threads under ASan/UBSan.
    std::array<std::string, 8> batch;
    for (size_t i = 0; i < batch.size(); i++)
      batch[i] = make_container(10, uint8_t(30 + i));
    std::barrier start(8);
    std::vector<std::thread> workers;
    for (size_t t = 0; t < 8; t++) {
      workers.emplace_back([&, t] {
        start.arrive_and_wait();
        for (int round = 0; round < 32; round++) {
          const auto &code = batch[(t + round) % batch.size()];
          if (auto s = init_shader(code))
            cache.Retain(digest_of(code), est_small, s);
        }
      });
    }
    for (auto &w : workers)
      w.join();
    expect(cache.Bytes() <= 2 * est_small && cache.Count() <= 2, "concurrent retain broke byte budget");
  }

  if (!wrong)
    printf("passed\n");
  return wrong ? 1 : 0;
}
