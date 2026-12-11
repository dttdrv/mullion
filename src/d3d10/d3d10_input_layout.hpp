#pragma once

#include "d3d10_util.hpp"

namespace mullion {

class MTLD3D10InputLayout final : public D3D10Child<ID3D10InputLayout, ID3D11InputLayout> {
public:
  using D3D10Child::D3D10Child;
};

}; // namespace mullion