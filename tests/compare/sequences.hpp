// random sequences of Direct3D 12 copies and clears over buffers and textures, with a model on the CPU of what each
// leaves in memory: a copy moves bytes as they are, and ClearUnorderedAccessViewUint on R32_UINT stores its first
// value, so every byte the GPU holds at the end has one right answer, or none: Direct3D 12 does not say what a copy
// into a buffer's footprint leaves in the padding between its rows (Microsoft Learn: "padding may exist between
// rows"), so the model marks those bytes unknown, and so is whatever a later copy takes from them. a sequence is the same on every implementation
// that runs it (its own generator, seeded), so compare.cpp's d3d12.sequences reads each resource back and judges
// each word by the model. the operations, each within what Direct3D 12 allows:
// - CopyBufferRegion between two buffers, at any byte offset and size;
// - CopyTextureRegion from a buffer's placed footprint into a box of a subresource (rows at 256-byte pitch, footprints
//   at 512-byte offsets: D3D12_TEXTURE_DATA_PITCH_ALIGNMENT and D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT), from a box
//   of one subresource to a point in another, and from a box of a subresource into a buffer's footprint;
// - ClearUnorderedAccessViewUint over a rectangle of one subresource, and over a range of a buffer's words;
// - the end of a command list, which the next continues on the same queue
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace sequences {

constexpr uint32_t buffers = 3, buffer_bytes = 64 << 10, textures = 2, side = 64, mips = 4, layers = 2;
constexpr uint32_t pitch_alignment = 256, placement_alignment = 512;

struct Random {
  uint64_t state;
  uint32_t
  next() {
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return uint32_t(state >> 33);
  }
  // in [0, n)
  uint32_t
  below(uint32_t n) {
    return n ? next() % n : 0;
  }
};

inline uint32_t
extent(uint32_t mip) {
  return side >> mip;
}

// one operation as the case records it and the model applies it. kinds: buffer copy, buffer to texture, texture to
// texture, texture to buffer, texture clear, buffer clear, end of a list
enum Kind { copy_buffer, upload, copy_texture, download, clear_texture, clear_buffer, end_list };

struct Op {
  Kind kind;
  uint32_t dst, src;         // resource indices (buffers or textures, by kind)
  uint32_t dst_sub, src_sub; // subresources: mip + layer * mips
  uint64_t dst_offset, src_offset, size;
  uint32_t x, y, sx, sy, w, h; // a destination point, a source box's corner and size; a clear's rectangle
  uint32_t value;
  std::string text() const {
    char t[160];
    switch (kind) {
    case copy_buffer:
      snprintf(t, sizeof(t), "copy b%u+%llu -> b%u+%llu, %llu bytes", src, (unsigned long long)src_offset, dst,
               (unsigned long long)dst_offset, (unsigned long long)size);
      break;
    case upload:
      snprintf(t, sizeof(t), "copy b%u+%llu (%ux%u) -> t%u.%u at (%u,%u)", src, (unsigned long long)src_offset, w, h, dst,
               dst_sub, x, y);
      break;
    case copy_texture:
      snprintf(t, sizeof(t), "copy t%u.%u (%u,%u %ux%u) -> t%u.%u at (%u,%u)", src, src_sub, sx, sy, w, h, dst, dst_sub, x, y);
      break;
    case download:
      snprintf(t, sizeof(t), "copy t%u.%u (%u,%u %ux%u) -> b%u+%llu", src, src_sub, sx, sy, w, h, dst,
               (unsigned long long)dst_offset);
      break;
    case clear_texture:
      snprintf(t, sizeof(t), "clear t%u.%u (%u,%u %ux%u) to %08x", dst, dst_sub, x, y, w, h, value);
      break;
    case clear_buffer:
      snprintf(t, sizeof(t), "clear b%u words %llu..+%llu to %08x", dst, (unsigned long long)dst_offset / 4,
               (unsigned long long)size / 4, value);
      break;
    case end_list:
      snprintf(t, sizeof(t), "end of list");
      break;
    }
    return t;
  }
};

// what the resources hold: each buffer's bytes, each subresource's words (R32_UINT, rows of extent(mip) words), and
// which of them have no one right value
struct Model {
  std::vector<std::vector<uint8_t>> buffer;
  std::vector<std::vector<std::vector<uint32_t>>> texture;
  std::vector<std::vector<bool>> buffer_unknown;
  std::vector<std::vector<std::vector<bool>>> texture_unknown;

  explicit Model(Random &r)
      : buffer(buffers, std::vector<uint8_t>(buffer_bytes)), texture(textures),
        buffer_unknown(buffers, std::vector<bool>(buffer_bytes)), texture_unknown(textures) {
    for (auto &b : buffer)
      for (auto &byte : b)
        byte = uint8_t(r.next());
    for (auto &t : texture)
      for (uint32_t sub = 0; sub < mips * layers; sub++) {
        uint32_t e = extent(sub % mips);
        t.emplace_back(e * e);
        for (auto &word : t.back())
          word = r.next();
      }
    for (uint32_t t = 0; t < textures; t++)
      for (uint32_t sub = 0; sub < mips * layers; sub++)
        texture_unknown[t].emplace_back(texture[t][sub].size());
  }

  uint32_t &
  texel(uint32_t t, uint32_t sub, uint32_t x, uint32_t y) {
    return texture[t][sub][y * extent(sub % mips) + x];
  }
  std::vector<bool>::reference
  unknown(uint32_t t, uint32_t sub, uint32_t x, uint32_t y) {
    return texture_unknown[t][sub][y * extent(sub % mips) + x];
  }

  void
  apply(const Op &o) {
    switch (o.kind) {
    case copy_buffer:
      std::copy_n(buffer[o.src].begin() + o.src_offset, o.size, buffer[o.dst].begin() + o.dst_offset);
      std::copy_n(buffer_unknown[o.src].begin() + o.src_offset, o.size, buffer_unknown[o.dst].begin() + o.dst_offset);
      break;
    case upload:
      for (uint32_t j = 0; j < o.h; j++)
        for (uint32_t i = 0; i < o.w; i++) {
          uint64_t at = o.src_offset + j * row_pitch(o.w) + i * 4;
          memcpy(&texel(o.dst, o.dst_sub, o.x + i, o.y + j), &buffer[o.src][at], 4);
          auto &u = buffer_unknown[o.src];
          unknown(o.dst, o.dst_sub, o.x + i, o.y + j) = u[at] || u[at + 1] || u[at + 2] || u[at + 3];
        }
      break;
    case copy_texture: {
      std::vector<uint32_t> box;
      std::vector<bool> box_unknown;
      for (uint32_t j = 0; j < o.h; j++)
        for (uint32_t i = 0; i < o.w; i++) {
          box.push_back(texel(o.src, o.src_sub, o.sx + i, o.sy + j));
          box_unknown.push_back(unknown(o.src, o.src_sub, o.sx + i, o.sy + j));
        }
      for (uint32_t j = 0; j < o.h; j++)
        for (uint32_t i = 0; i < o.w; i++) {
          texel(o.dst, o.dst_sub, o.x + i, o.y + j) = box[j * o.w + i];
          unknown(o.dst, o.dst_sub, o.x + i, o.y + j) = box_unknown[j * o.w + i];
        }
      break;
    }
    case download:
      for (uint32_t j = 0; j < o.h; j++) {
        uint64_t row = o.dst_offset + j * row_pitch(o.w);
        for (uint32_t i = 0; i < o.w; i++) {
          memcpy(&buffer[o.dst][row + i * 4], &texel(o.src, o.src_sub, o.sx + i, o.sy + j), 4);
          std::fill_n(buffer_unknown[o.dst].begin() + row + i * 4, 4, bool(unknown(o.src, o.src_sub, o.sx + i, o.sy + j)));
        }
        // the padding to the next row
        if (j + 1 < o.h)
          std::fill_n(buffer_unknown[o.dst].begin() + row + o.w * 4, row_pitch(o.w) - o.w * 4, true);
      }
      break;
    case clear_texture:
      for (uint32_t j = 0; j < o.h; j++)
        for (uint32_t i = 0; i < o.w; i++) {
          texel(o.dst, o.dst_sub, o.x + i, o.y + j) = o.value;
          unknown(o.dst, o.dst_sub, o.x + i, o.y + j) = false;
        }
      break;
    case clear_buffer:
      for (uint64_t at = o.dst_offset; at < o.dst_offset + o.size; at += 4)
        memcpy(&buffer[o.dst][at], &o.value, 4);
      std::fill_n(buffer_unknown[o.dst].begin() + o.dst_offset, o.size, false);
      break;
    case end_list:
      break;
    }
  }

  static uint32_t
  row_pitch(uint32_t width) {
    return (width * 4 + pitch_alignment - 1) / pitch_alignment * pitch_alignment;
  }
};

// a box of a subresource, its size from 1 to the whole of it, edges often at the subresource's own
inline void
box(Random &r, uint32_t e, uint32_t &x, uint32_t &y, uint32_t &w, uint32_t &h) {
  w = 1 + r.below(e);
  h = 1 + r.below(e);
  x = r.below(e - w + 1);
  y = r.below(e - h + 1);
}

// a footprint's offset in a buffer, placement-aligned, with room for h rows of w words at the row pitch
inline uint64_t
footprint_offset(Random &r, uint32_t w, uint32_t h) {
  uint64_t bytes = uint64_t(Model::row_pitch(w)) * (h - 1) + w * 4;
  uint64_t slots = (buffer_bytes - bytes) / placement_alignment + 1;
  return uint64_t(r.below(uint32_t(slots))) * placement_alignment;
}

inline std::vector<Op>
generate(Random &r, uint32_t count) {
  std::vector<Op> ops;
  for (uint32_t n = 0; n < count; n++) {
    Op o = {};
    switch (r.below(8)) {
    case 0:
    case 1: {
      o.kind = copy_buffer;
      o.src = r.below(buffers);
      o.dst = (o.src + 1 + r.below(buffers - 1)) % buffers;
      // sizes from one byte to a third of a buffer, offsets at any byte
      o.size = 1 + r.below(r.below(2) ? 64 : buffer_bytes / 3);
      o.src_offset = r.below(uint32_t(buffer_bytes - o.size + 1));
      o.dst_offset = r.below(uint32_t(buffer_bytes - o.size + 1));
      break;
    }
    case 2:
      o.kind = upload;
      o.src = r.below(buffers);
      o.dst = r.below(textures);
      o.dst_sub = r.below(mips * layers);
      box(r, extent(o.dst_sub % mips), o.x, o.y, o.w, o.h);
      o.src_offset = footprint_offset(r, o.w, o.h);
      break;
    case 3: {
      o.kind = copy_texture;
      o.src = r.below(textures);
      o.dst = r.below(textures);
      o.src_sub = r.below(mips * layers);
      o.dst_sub = r.below(mips * layers);
      if (o.src == o.dst && o.src_sub == o.dst_sub)
        o.dst_sub = (o.dst_sub + 1) % (mips * layers);
      uint32_t es = extent(o.src_sub % mips), ed = extent(o.dst_sub % mips), e = es < ed ? es : ed;
      box(r, e, o.sx, o.sy, o.w, o.h);
      o.sx = r.below(es - o.w + 1);
      o.sy = r.below(es - o.h + 1);
      o.x = r.below(ed - o.w + 1);
      o.y = r.below(ed - o.h + 1);
      break;
    }
    case 4:
      o.kind = download;
      o.src = r.below(textures);
      o.dst = r.below(buffers);
      o.src_sub = r.below(mips * layers);
      box(r, extent(o.src_sub % mips), o.sx, o.sy, o.w, o.h);
      o.dst_offset = footprint_offset(r, o.w, o.h);
      break;
    case 5:
      o.kind = clear_texture;
      o.dst = r.below(textures);
      o.dst_sub = r.below(mips * layers);
      box(r, extent(o.dst_sub % mips), o.x, o.y, o.w, o.h);
      o.value = r.next();
      break;
    case 6: {
      o.kind = clear_buffer;
      o.dst = r.below(buffers);
      uint32_t words = buffer_bytes / 4, count = 1 + r.below(r.below(2) ? 16 : words / 2);
      o.dst_offset = uint64_t(r.below(words - count + 1)) * 4;
      o.size = uint64_t(count) * 4;
      o.value = r.next();
      break;
    }
    default:
      o.kind = end_list;
      break;
    }
    ops.push_back(o);
  }
  return ops;
}

} // namespace sequences
