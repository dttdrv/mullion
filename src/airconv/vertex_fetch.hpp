#pragma once

#include "air_type.hpp"
#include "nt/air_builder.hpp"
#include "../winemetal/winemetal.h"

namespace mullion::air {

// an element of a vertex buffer of `length` bytes, as four floats or four integers
llvm::Value *FetchVertexElement(
    llvm::air::AIRBuilder &air, AirType &types, WMTAttributeFormat format, llvm::Value *buffer, llvm::Value *offset,
    llvm::Value *length, llvm::Value *table
);

} // namespace mullion::air
