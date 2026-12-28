#pragma once

#include "airconv_public.h"
#include "com/com_guid.hpp"
#include "d3d11_device.hpp"
#include "sha1/sha1_util.hpp"
#include "util_hash.hpp"

#include <algorithm>
#include <span>
#include <type_traits>

namespace mullion {
struct InputLayout {
  std::span<const SM50_IA_INPUT_ELEMENT> elements;
  uint32_t slot_mask;
  Sha1Digest digest;
};
class Shader;
} // namespace mullion
using ManagedInputLayout = const mullion::InputLayout *;

DEFINE_COM_INTERFACE("b56c6a99-80cf-4c7f-a756-9e9ceb38730f",
                     IMTLD3D11InputLayout)
    : public ID3D11InputLayout {
  virtual ManagedInputLayout GetManagedInputLayout() = 0;
  // the context's hold on what is bound: without the application's count, which holds the device
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

DEFINE_COM_INTERFACE("fd58f76b-7c22-4605-b43c-28048c8b4a64",
                     IMTLD3D11StreamOutputLayout)
    : public ID3D11GeometryShader {
  virtual uint32_t STDMETHODCALLTYPE GetStreamOutputElements(
      const SM50_STREAM_OUTPUT_ELEMENT2 **ppElements,
      uint32_t Strides[4]) = 0;
  virtual mullion::Sha1Digest &Digest() = 0;
  virtual UINT RasterizedStream() = 0;
};

using MTL_INPUT_LAYOUT_DESC = std::vector<SM50_IA_INPUT_ELEMENT>;
static_assert(std::has_unique_object_representations_v<SM50_IA_INPUT_ELEMENT>);

// stream output after `GeometryShader`, or after the stage before it when null
struct MTL_STREAM_OUTPUT_DESC {
  mullion::Shader *GeometryShader;
  uint32_t RasterizedStream;
  uint32_t Strides[4];
  std::vector<SM50_STREAM_OUTPUT_ELEMENT2> Elements;
};

namespace std {
template <> struct hash<MTL_INPUT_LAYOUT_DESC> {
  size_t operator()(const MTL_INPUT_LAYOUT_DESC &v) const noexcept {
    return v.empty() ? 0 : hash<string_view>{}({reinterpret_cast<const char *>(v.data()), span(v).size_bytes()});
  }
};

template <> struct equal_to<MTL_INPUT_LAYOUT_DESC> {
  bool operator()(const MTL_INPUT_LAYOUT_DESC &x, const MTL_INPUT_LAYOUT_DESC &y) const noexcept {
    return ranges::equal(as_bytes(span(x)), as_bytes(span(y)));
  }
};

template <> struct hash<MTL_STREAM_OUTPUT_DESC> {
  size_t operator()(const MTL_STREAM_OUTPUT_DESC &v) const noexcept {
    mullion::HashState state;
    state.add(std::hash<const void *>{}(v.GeometryShader));
    state.add(v.RasterizedStream);
    state.add(v.Strides[0]);
    state.add(v.Strides[1]);
    state.add(v.Strides[2]);
    state.add(v.Strides[3]);
    for (auto &element : v.Elements) {
      state.add(std::hash<string_view>{}(
          {reinterpret_cast<const char *>(&element), sizeof(element)}));
    }
    return state;
  };
};

template <> struct equal_to<MTL_STREAM_OUTPUT_DESC> {
  bool operator()(const MTL_STREAM_OUTPUT_DESC &x,
                  const MTL_STREAM_OUTPUT_DESC &y) const {
    auto binsize =
        x.Elements.size() * sizeof(SM50_STREAM_OUTPUT_ELEMENT2);
    return x.GeometryShader == y.GeometryShader && x.RasterizedStream == y.RasterizedStream && x.Strides[0] == y.Strides[0] && x.Strides[1] == y.Strides[1] &&
           x.Strides[2] == y.Strides[2] && x.Strides[3] == y.Strides[3] && x.Elements.size() == y.Elements.size() &&
           (std::string_view({reinterpret_cast<const char *>(x.Elements.data()), binsize}) ==
            std::string_view({reinterpret_cast<const char *>(y.Elements.data()), binsize}));
  };
};

} // namespace std
