#pragma once

namespace mullion {

template <typename View> struct ViewDimensions;

// each descriptor has its own dimension enum. only shader views have a mip range.
template <typename View> struct WholeTextureView {
  using D = ViewDimensions<View>;
  View &out;
  UINT levels;

  void
  mips(auto &range) const {
    if constexpr (requires { range.MipLevels; })
      range.MipLevels = levels;
  }

  void
  line(UINT slices) const {
    if (slices == 1) {
      out.ViewDimension = D::line;
      mips(out.Texture1D);
    } else {
      out.ViewDimension = D::lines;
      out.Texture1DArray.ArraySize = slices;
      mips(out.Texture1DArray);
    }
  }

  void
  plane(UINT slices) const {
    if (slices == 1) {
      out.ViewDimension = D::plane;
      mips(out.Texture2D);
    } else {
      out.ViewDimension = D::planes;
      out.Texture2DArray.ArraySize = slices;
      mips(out.Texture2DArray);
    }
  }

  void
  multisample(UINT slices) const {
    if (slices == 1) {
      out.ViewDimension = D::multisample;
    } else {
      out.ViewDimension = D::multisamples;
      out.Texture2DMSArray.ArraySize = slices;
    }
  }

  void
  volume(UINT depth) const {
    out.ViewDimension = D::volume;
    if constexpr (requires { out.Texture3D.WSize; })
      out.Texture3D.WSize = depth;
    else
      mips(out.Texture3D);
  }
};

} // namespace mullion
