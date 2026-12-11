#pragma once

#include "d3d10_util.hpp"

namespace mullion {

class MTLD3D10VertexShader final : public D3D10Child<ID3D10VertexShader, ID3D11VertexShader> {
public:
  using ImplementedInterface = ID3D10VertexShader;

  using D3D10Child::D3D10Child;
};

class MTLD3D10PixelShader final : public D3D10Child<ID3D10PixelShader, ID3D11PixelShader> {
public:
  using ImplementedInterface = ID3D10PixelShader;

  using D3D10Child::D3D10Child;
};

class MTLD3D10GeometryShader final : public D3D10Child<ID3D10GeometryShader, ID3D11GeometryShader> {
public:
  using ImplementedInterface = ID3D10GeometryShader;

  using D3D10Child::D3D10Child;
};

} // namespace mullion