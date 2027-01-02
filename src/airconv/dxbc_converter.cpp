#include <string_view>
#include <array>
#include <unordered_map>
#include <mutex>
#include "dxbc_converter.hpp"
#include "transforms/waiting_loops.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/ShaderBinary.h"
#include "airconv_error.hpp"
#include "d3d12.h"
#include "../winemetal/winemetal.h"
#include "llvm/ADT/STLExtras.h"
#include "air_typed.hpp"
#include "llvm/TargetParser/Triple.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/FMF.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Value.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/xxhash.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include <bit>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "metallib_writer.hpp"
#include "nt/air_builder.hpp"
#include "shader_common.hpp"
#include "tessellation_limits.hpp"

#include "airconv_context.hpp"

#include "ftl.hpp"

class SM50CompiledBitcodeInternal {
public:
  llvm::SmallVector<char, 0> vec;
};

class SM50ErrorInternal {
public:
  llvm::SmallVector<char, 0> buf;
};

namespace mullion::dxbc {

inline mullion::shader::common::ResourceType
to_shader_resource_type(microsoft::D3D10_SB_RESOURCE_DIMENSION dim) {
  switch (dim) {
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_UNKNOWN:
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_BUFFER:
  case microsoft::D3D11_SB_RESOURCE_DIMENSION_RAW_BUFFER:
  case microsoft::D3D11_SB_RESOURCE_DIMENSION_STRUCTURED_BUFFER:
    return shader::common::ResourceType::TextureBuffer;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURE1D:
    return shader::common::ResourceType::Texture1D;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D:
    return shader::common::ResourceType::Texture2D;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DMS:
    return shader::common::ResourceType::Texture2DMultisampled;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D:
    return shader::common::ResourceType::Texture3D;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBE:
    return shader::common::ResourceType::TextureCube;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURE1DARRAY:
    return shader::common::ResourceType::Texture1DArray;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DARRAY:
    return shader::common::ResourceType::Texture2DArray;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DMSARRAY:
    return shader::common::ResourceType::Texture2DMultisampledArray;
  case microsoft::D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBEARRAY:
    return shader::common::ResourceType::TextureCubeArray;
  }
  assert(0 && "invalid D3D10_SB_RESOURCE_DIMENSION");
};

inline mullion::shader::common::ScalerDataType
to_shader_scaler_type(microsoft::D3D10_SB_RESOURCE_RETURN_TYPE type) {
  switch (type) {

  case microsoft::D3D10_SB_RETURN_TYPE_UNORM:
  case microsoft::D3D10_SB_RETURN_TYPE_SNORM:
  case microsoft::D3D10_SB_RETURN_TYPE_FLOAT:
    return shader::common::ScalerDataType::Float;
  case microsoft::D3D10_SB_RETURN_TYPE_SINT:
    return shader::common::ScalerDataType::Int;
  case microsoft::D3D10_SB_RETURN_TYPE_UINT:
    return shader::common::ScalerDataType::Uint;
  case microsoft::D3D10_SB_RETURN_TYPE_MIXED:
    return shader::common::ScalerDataType::Uint; // kinda weird but ok
  case microsoft::D3D11_SB_RETURN_TYPE_DOUBLE:
  case microsoft::D3D11_SB_RETURN_TYPE_CONTINUED:
  case microsoft::D3D11_SB_RETURN_TYPE_UNUSED:
    break;
  }
  llvm_unreachable("invalid D3D10_SB_RESOURCE_RETURN_TYPE");
}

uint32_t next_pow2(uint32_t x) {
  return x == 1 ? 1 : 1 << (32 - __builtin_clz(x - 1));
}


llvm::Value *
shader_variable(
    llvm::air::AIRBuilder &air, llvm::Function &entry, llvm::Constant *initial, llvm::StringRef name, bool constant
) {
  // the validating compiler treats even an in-range access to a shader-global table as an invalid load on an
  // indirect-capable pipeline. use the same per-thread storage as a writable DXIL variable in that case.
  if (constant && !air.Has(SM50_SHADER_FLAG_GUARD_CBUFFER_LOADS))
    return new llvm::GlobalVariable(
        *entry.getParent(), initial->getType(), true, llvm::GlobalValue::InternalLinkage, initial, name, nullptr,
        llvm::GlobalValue::NotThreadLocal, unsigned(air::AddressSpace::constant)
    );

  auto &block = entry.getEntryBlock();
  llvm::IRBuilder<> ir(&block, block.getFirstInsertionPt());
  auto local = ir.CreateAlloca(initial->getType());
  if (!llvm::isa<llvm::UndefValue>(initial))
    ir.CreateStore(initial, local);
  return local;
}

void setup_immediate_constant_buffer(
  const ShaderInfo *shader_info, io_binding_map &resource_map, llvm::air::AIRBuilder &air
) {
  if (!shader_info->immConstantBufferData.size()) {
    return;
  }
  auto &context = air.builder.getContext();
  auto type = llvm::ArrayType::get(air.getIntTy(4), shader_info->immConstantBufferData.size());
  auto const_data = llvm::ConstantArray::get(
    type,
    shader_info->immConstantBufferData |
      [&](auto data) {
        return llvm::ConstantVector::get(
          {llvm::ConstantInt::get(context, llvm::APInt{32, data[0], false}),
           llvm::ConstantInt::get(context, llvm::APInt{32, data[1], false}),
           llvm::ConstantInt::get(context, llvm::APInt{32, data[2], false}),
           llvm::ConstantInt::get(context, llvm::APInt{32, data[3], false})}
        );
      }
  );
  resource_map.icb_type = type;
  resource_map.icb = shader_variable(air, *air.builder.GetInsertBlock()->getParent(), const_data, "icb", true);
}

void setup_tgsm(
  const ShaderInfo *shader_info, io_binding_map &resource_map,
  air::AirType &types, llvm::Module &module
) {
  for (auto &[id, tgsm] : shader_info->tgsmMap) {
    auto type = llvm::ArrayType::get(types._int, tgsm.size_in_uint);
    llvm::GlobalVariable *tgsm_h = new llvm::GlobalVariable(
      module, type, false, llvm::GlobalValue::InternalLinkage,
      llvm::UndefValue::get(type), "g" + std::to_string(id), nullptr,
      llvm::GlobalValue::NotThreadLocal, 3
    );
    tgsm_h->setAlignment(llvm::Align(4));
    resource_map.tgsm_map[id] = {tgsm.structured ? tgsm.stride : 0, tgsm_h};
  }
}

PulledDraw::PulledDraw(
    air::FunctionSignatureBuilder &signature, air::AirType &types, SM50_INDEX_BUFFER_FORMAT format
) :
    format(format),
    types(types),
    view_type(llvm::StructType::get(types._int->getContext(), {types._long, types._int, types._int})) {
  arguments_idx = signature.DefineInput(air::ArgumentBindingBuffer{
      .location_index = SM50_BINDING_INDEX_DRAW_ARGUMENTS,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = format ? air::MSLWhateverStruct{"draw_indexed_arguments", types._mullion_draw_indexed_arguments}
                     : air::MSLWhateverStruct{"draw_arguments", types._mullion_draw_arguments},
      .arg_name = "draw_arguments",
  });
  air::MSLRepresentableType type = air::MSLUint{};
  switch (format) {
  case SM50_INDEX_BUFFER_FORMAT_NONE:
    return;
  case SM50_INDEX_BUFFER_FORMAT_UINT16:
    type = air::MSLUshort{};
    break;
  case SM50_INDEX_BUFFER_FORMAT_UINT32:
    break;
  case SM50_INDEX_BUFFER_FORMAT_VIEW:
    type = air::MSLWhateverStruct{"index_buffer_view", view_type};
    break;
  }
  buffer_idx = signature.DefineInput(air::ArgumentBindingBuffer{
      .location_index = SM50_BINDING_INDEX_INDEX_BUFFER,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::device,
      .type = std::move(type),
  });
}

void
PulledDraw::load(llvm::IRBuilder<> &ir, llvm::Function *function) {
  builder = &ir;
  arguments = function->getArg(arguments_idx);
  indexed = ir.getInt1(format != SM50_INDEX_BUFFER_FORMAT_NONE);
  if (format == SM50_INDEX_BUFFER_FORMAT_NONE)
    return;
  buffer = function->getArg(buffer_idx);
  if (format == SM50_INDEX_BUFFER_FORMAT_VIEW) {
    view_format = ir.CreateLoad(types._int, ir.CreateStructGEP(view_type, buffer, 2));
    indexed = ir.CreateICmpNE(view_format, ir.getInt32(0));
  }
  start = argument(2);
}

llvm::Value *
PulledDraw::argument(uint32_t field) const {
  return builder->CreateLoad(types._int, builder->CreateConstGEP1_32(types._int, arguments, field));
}

llvm::Value *
PulledDraw::index(llvm::Value *position) const {
  switch (format) {
  case SM50_INDEX_BUFFER_FORMAT_NONE:
    return position;
  case SM50_INDEX_BUFFER_FORMAT_VIEW:
    return builder->CreateSelect(indexed, index_from_view(builder->CreateAdd(start, position)), position);
  case SM50_INDEX_BUFFER_FORMAT_UINT16:
  case SM50_INDEX_BUFFER_FORMAT_UINT32:
    break;
  }
  auto type = format == SM50_INDEX_BUFFER_FORMAT_UINT16 ? builder->getInt16Ty() : types._int;
  auto index = builder->CreateLoad(type, builder->CreateGEP(type, buffer, {builder->CreateAdd(start, position)}));
  return builder->CreateZExt(index, types._int);
}

void
PulledDraw::set_vertex(io_binding_map &resource, llvm::Value *index, llvm::Value *instance) const {
  auto first = [&](uint32_t field) {
    return format ? builder->CreateSelect(indexed, argument(field), argument(field - 1)) : argument(field - 1);
  };
  resource.vertex_id = index;
  resource.base_vertex_id = first(3);
  resource.vertex_id_with_base = builder->CreateAdd(index, resource.base_vertex_id);
  resource.instance_id = instance;
  resource.base_instance_id = first(4);
  resource.instance_id_with_base = builder->CreateAdd(instance, resource.base_instance_id);
}

llvm::Value *
PulledDraw::index_from_view(llvm::Value *position) const {
  // a view is {GPU address, size, DXGI format}, and an index is one or two ushorts of it. past its end they are 0
  constexpr uint32_t kFormatR32Uint = 42; // DXGI_FORMAT_R32_UINT
  auto ushort_ptr = builder->getPtrTy((uint32_t)air::AddressSpace::device);
  auto wide = builder->CreateICmpEQ(view_format, builder->getInt32(kFormatR32Uint));
  // the byte offset wraps at 32 bits. the check that the whole index fits must not (D3D11.3 8.19).
  auto bytes = builder->CreateSelect(wide, builder->getInt32(4), builder->getInt32(2));
  auto offset = builder->CreateZExt(builder->CreateMul(position, bytes), types._long);
  auto in_view = builder->CreateICmpULE(
      builder->CreateAdd(offset, builder->CreateZExt(bytes, types._long)),
      builder->CreateZExt(builder->CreateLoad(types._int, builder->CreateStructGEP(view_type, buffer, 1)), types._long)
  );
  // outside the view both loads read the view itself, and their value is discarded
  auto p = builder->CreateSelect(
      in_view,
      builder->CreateIntToPtr(
          // an indirect command's view is only 4-byte aligned
          builder->CreateAdd(
              builder->CreateAlignedLoad(types._long, builder->CreateStructGEP(view_type, buffer, 0), llvm::Align(4)),
              offset
          ),
          ushort_ptr
      ),
      builder->CreatePointerCast(buffer, ushort_ptr)
  );
  auto lo = builder->CreateZExt(builder->CreateLoad(builder->getInt16Ty(), p), types._int);
  auto hi = builder->CreateZExt(
      builder->CreateLoad(builder->getInt16Ty(), builder->CreateGEP(builder->getInt16Ty(), p, {builder->CreateZExt(wide, types._int)})),
      types._int
  );
  return builder->CreateSelect(
      in_view, builder->CreateOr(lo, builder->CreateSelect(wide, builder->CreateShl(hi, 16), builder->getInt32(0))),
      builder->getInt32(0)
  );
}

void setup_temp_register(
  const ShaderInfo *shader_info, io_binding_map &resource_map,
  air::AirType &types, llvm::Module &module, llvm::IRBuilder<> &builder
) {
  resource_map.temp = alloca_registers(builder, types._int, types._float, 4 * shader_info->tempRegisterCount);
  for (auto &phase : shader_info->phases) {
    resource_map.phases.push_back({});
    auto &phase_temp = resource_map.phases.back();
    phase_temp.temp = alloca_registers(builder, types._int, types._float, 4 * phase.tempRegisterCount);

    for (auto &[idx, info] : phase.indexableTempRegisterCounts) {
      auto &[numRegisters, mask] = info;
      auto channel_count = std::bit_width(mask);
      auto type_int_vec = llvm::ArrayType::get(types._int, numRegisters * channel_count);
      auto ptr_int_vec = builder.CreateAlloca(type_int_vec);
      phase_temp.indexable_temp_map[idx] = {
        ptr_int_vec, ptr_int_vec, (uint32_t)channel_count, type_int_vec
      };
    }
  }
  for (auto &[idx, info] : shader_info->indexableTempRegisterCounts) {
    auto &[numRegisters, mask] = info;
    auto channel_count = std::bit_width(mask);
    auto type_int_vec = llvm::ArrayType::get(types._int, numRegisters * channel_count);
    auto ptr_int_vec = builder.CreateAlloca(type_int_vec);
    resource_map.indexable_temp_map[idx] = {
      ptr_int_vec, ptr_int_vec, (uint32_t)channel_count, type_int_vec
    };
  }
  if (shader_info->use_cmp_exch) {
    resource_map.cmp_exch_temp = builder.CreateAlloca(types._int);
  }
}

SM50_SHADER_FLAG
host_shader_flags() {
#if defined(__APPLE__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 260000
  return SM50_SHADER_FLAG(0);
#elif defined(__APPLE__)
  if (__builtin_available(macOS 26.0, *))
    return SM50_SHADER_FLAG(0);
  return SM50_SHADER_FLAG_METAL32;
#else
  return SM50_SHADER_FLAG(0);
#endif
}

void
setup_metal_version(llvm::Module &module, SM50_SHADER_FLAG flags, bool coherent_texture) {
  using namespace llvm;
  auto &context = module.getContext();
  auto number = [&](uint32_t value) -> Metadata * {
    return ConstantAsMetadata::get(ConstantInt::get(context, APInt{32, value, false}));
  };
  auto version = [&](uint32_t air_minor, uint32_t metal_major, uint32_t metal_minor) {
    module.getOrInsertNamedMetadata("air.version")
        ->addOperand(MDTuple::get(context, {number(2), number(air_minor), number(0)}));
    module.getOrInsertNamedMetadata("air.language_version")
        ->addOperand(
            MDTuple::get(
                context, {MDString::get(context, "Metal"), number(metal_major), number(metal_minor), number(0)}
            )
        );
  };
  if (coherent_texture || (flags & SM50_SHADER_FLAG_METAL32)) {
    version(7, 3, 2);
    module.setTargetTriple(llvm::Triple("air64-apple-macosx15.0.0"));
  } else {
    version(8, 4, 0);
    module.setTargetTriple(llvm::Triple("air64_v28-apple-macosx26.0.0"));
  }
}

RegisterComponentType
component_type_from_pixel_format(air::MTLPixelFormat format) {
  switch (format) {
  case air::MTLPixelFormat::R8Sint:
  case air::MTLPixelFormat::R16Sint:
  case air::MTLPixelFormat::RG8Sint:
  case air::MTLPixelFormat::R32Sint:
  case air::MTLPixelFormat::RG16Sint:
  case air::MTLPixelFormat::RGBA8Sint:
  case air::MTLPixelFormat::RG32Sint:
  case air::MTLPixelFormat::RGBA16Sint:
  case air::MTLPixelFormat::RGBA32Sint:
    return RegisterComponentType::Int;
  case air::MTLPixelFormat::R8Uint:
  case air::MTLPixelFormat::R16Uint:
  case air::MTLPixelFormat::RG8Uint:
  case air::MTLPixelFormat::R32Uint:
  case air::MTLPixelFormat::RG16Uint:
  case air::MTLPixelFormat::RGBA8Uint:
  case air::MTLPixelFormat::RGB10A2Uint:
  case air::MTLPixelFormat::RG32Uint:
  case air::MTLPixelFormat::RGBA16Uint:
  case air::MTLPixelFormat::RGBA32Uint:
    return RegisterComponentType::Uint;
  case air::MTLPixelFormat::A8Unorm:
  case air::MTLPixelFormat::R8Unorm:
  case air::MTLPixelFormat::R8Unorm_sRGB:
  case air::MTLPixelFormat::R8Snorm:
  case air::MTLPixelFormat::R16Unorm:
  case air::MTLPixelFormat::R16Snorm:
  case air::MTLPixelFormat::R16Float:
  case air::MTLPixelFormat::RG8Unorm:
  case air::MTLPixelFormat::RG8Unorm_sRGB:
  case air::MTLPixelFormat::RG8Snorm:
  case air::MTLPixelFormat::B5G6R5Unorm:
  case air::MTLPixelFormat::A1BGR5Unorm:
  case air::MTLPixelFormat::ABGR4Unorm:
  case air::MTLPixelFormat::BGR5A1Unorm:
  case air::MTLPixelFormat::R32Float:
  case air::MTLPixelFormat::RG16Unorm:
  case air::MTLPixelFormat::RG16Snorm:
  case air::MTLPixelFormat::RG16Float:
  case air::MTLPixelFormat::RGBA8Unorm:
  case air::MTLPixelFormat::RGBA8Unorm_sRGB:
  case air::MTLPixelFormat::RGBA8Snorm:
  case air::MTLPixelFormat::BGRA8Unorm:
  case air::MTLPixelFormat::BGRA8Unorm_sRGB:
  case air::MTLPixelFormat::RGB10A2Unorm:
  case air::MTLPixelFormat::RG11B10Float:
  case air::MTLPixelFormat::RGB9E5Float:
  case air::MTLPixelFormat::BGR10A2Unorm:
  case air::MTLPixelFormat::BGR10_XR:
  case air::MTLPixelFormat::BGR10_XR_sRGB:
  case air::MTLPixelFormat::RG32Float:
  case air::MTLPixelFormat::RGBA16Unorm:
  case air::MTLPixelFormat::RGBA16Snorm:
  case air::MTLPixelFormat::RGBA16Float:
  case air::MTLPixelFormat::BGRA10_XR:
  case air::MTLPixelFormat::BGRA10_XR_sRGB:
  case air::MTLPixelFormat::RGBA32Float:
  case air::MTLPixelFormat::BC1_RGBA:
  case air::MTLPixelFormat::BC1_RGBA_sRGB:
  case air::MTLPixelFormat::BC2_RGBA:
  case air::MTLPixelFormat::BC2_RGBA_sRGB:
  case air::MTLPixelFormat::BC3_RGBA:
  case air::MTLPixelFormat::BC3_RGBA_sRGB:
  case air::MTLPixelFormat::BC4_RUnorm:
  case air::MTLPixelFormat::BC4_RSnorm:
  case air::MTLPixelFormat::BC5_RGUnorm:
  case air::MTLPixelFormat::BC5_RGSnorm:
  case air::MTLPixelFormat::BC6H_RGBFloat:
  case air::MTLPixelFormat::BC6H_RGBUfloat:
  case air::MTLPixelFormat::BC7_RGBAUnorm:
  case air::MTLPixelFormat::BC7_RGBAUnorm_sRGB:
    return RegisterComponentType::Float;
  default:
    break;
  }
  return RegisterComponentType::Unknown;
}

// each write to memory runs only while `live` holds; an atomic skipped returns 0, as one after a discard may
// (D3D11.3 16.13)
static void
gate_writes(llvm::Function &function, llvm::Value *live) {
  std::vector<llvm::Instruction *> writes;
  for (auto &i : llvm::instructions(function)) {
    if (auto store = llvm::dyn_cast<llvm::StoreInst>(&i); store && store->getPointerAddressSpace() == 1)
      writes.push_back(store);
    if (auto call = llvm::dyn_cast<llvm::CallInst>(&i); call && call->getCalledFunction()) {
      auto name = call->getCalledFunction()->getName();
      if (name.starts_with("air.write_") || name.contains("_texel_write") || name.starts_with("air.atomic_") ||
          (name.starts_with("air.atomic.global.") && !name.starts_with("air.atomic.global.load.")))
        writes.push_back(call);
    }
  }
  for (auto write : writes) {
    auto head = write->getParent();
    auto then = llvm::SplitBlockAndInsertIfThen(
        new llvm::LoadInst(llvm::Type::getInt1Ty(function.getContext()), live, "", write->getIterator()), write, false
    );
    write->moveBefore(then->getIterator());
    if (write->use_empty())
      continue;
    auto phi = llvm::PHINode::Create(write->getType(), 2, "", then->getSuccessor(0)->begin());
    write->replaceAllUsesWith(phi);
    phi->addIncoming(write, then->getParent());
    phi->addIncoming(llvm::Constant::getNullValue(write->getType()), head);
  }
}

static void
logic_output(struct context &ctx, const SM50_SHADER_BLEND &blend, uint32_t rt, llvm::Value *held, uint32_t format) {
  auto &ir = ctx.builder;
  auto output = ir.CreateConstInBoundsGEP2_32(
    llvm::ArrayType::get(ctx.types._int4, ctx.resource.output_element_count), ctx.resource.output.ptr_int4, 0, rt
  );
  auto source = ir.CreateLoad(ctx.types._int4, output);
  llvm::Value *result = source;
  for (unsigned k = 0; k < 4; k++) {
    // stored channel k holds output component c
    auto c = (format & SM50_PIXEL_FORMAT_CHANNELS) ? SM50_PIXEL_FORMAT_CHANNEL(format, k) : k;
    auto x = ir.CreateExtractElement(source, c), y = ir.CreateExtractElement(held, k);
    llvm::Value *r;
    switch (blend.logic_op) {
    case D3D12_LOGIC_OP_CLEAR: r = ir.getInt32(0); break;
    case D3D12_LOGIC_OP_SET: r = ir.getInt32(~0u); break;
    case D3D12_LOGIC_OP_COPY: r = x; break;
    case D3D12_LOGIC_OP_COPY_INVERTED: r = ir.CreateNot(x); break;
    case D3D12_LOGIC_OP_NOOP: r = y; break;
    case D3D12_LOGIC_OP_INVERT: r = ir.CreateNot(y); break;
    case D3D12_LOGIC_OP_AND: r = ir.CreateAnd(x, y); break;
    case D3D12_LOGIC_OP_NAND: r = ir.CreateNot(ir.CreateAnd(x, y)); break;
    case D3D12_LOGIC_OP_OR: r = ir.CreateOr(x, y); break;
    case D3D12_LOGIC_OP_NOR: r = ir.CreateNot(ir.CreateOr(x, y)); break;
    case D3D12_LOGIC_OP_XOR: r = ir.CreateXor(x, y); break;
    case D3D12_LOGIC_OP_EQUIV: r = ir.CreateNot(ir.CreateXor(x, y)); break;
    case D3D12_LOGIC_OP_AND_REVERSE: r = ir.CreateAnd(x, ir.CreateNot(y)); break;
    case D3D12_LOGIC_OP_AND_INVERTED: r = ir.CreateAnd(ir.CreateNot(x), y); break;
    case D3D12_LOGIC_OP_OR_REVERSE: r = ir.CreateOr(x, ir.CreateNot(y)); break;
    default: r = ir.CreateOr(ir.CreateNot(x), y); break; // D3D12_LOGIC_OP_OR_INVERTED
    }
    // Metal saturates an oversized result. D3D truncates it.
    if (auto bits = blend.bits[rt][k]; bits && bits < 32)
      r = ir.CreateAnd(r, ir.getInt32((1u << bits) - 1));
    result = ir.CreateInsertElement(result, r, c);
  }
  ir.CreateStore(result, output);
}

// whether a conservative rasterizer leaves out the pixel at `position`: its square, a unit wide, has no point in the
// polygon with these window coordinates (SM50_CONSERVATIVE_VARYINGS). the separating axis test: the axes, then each
// edge's normal; a repeated corner's edge of no length separates nothing. and whether the square is inside the polygon,
// every edge having all of it (SV_InnerCoverage), which a polygon of no area has of no square: its edges go both ways
static std::pair<llvm::Value *, llvm::Value *>
conservative_overlap(llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, llvm::Value *position, llvm::Value *const *window) {
  using llvm::air::AIRBuilder;
  auto f = [&](double v) { return air.getFloat(v); };
  auto abs = [&](llvm::Value *v) { return air.CreateFPUnOp(AIRBuilder::fabs, v, false); };
  auto min = [&](llvm::Value *l, llvm::Value *r) { return air.CreateFPBinOp(AIRBuilder::fmin, l, r, false); };
  auto max = [&](llvm::Value *l, llvm::Value *r) { return air.CreateFPBinOp(AIRBuilder::fmax, l, r, false); };
  // the pixel's center; a 256th of a pixel more than half a pixel around it, the uncertainty tier 2 has room for
  const double half = 0.5 + 1.0 / 256;
  const uint32_t n = SM50_CONSERVATIVE_CORNERS;
  llvm::Value *center[2];
  for (uint32_t axis = 0; axis < 2; axis++)
    center[axis] = builder.CreateFAdd(
        air.CreateFPUnOp(AIRBuilder::floor, builder.CreateExtractElement(position, axis), false), f(0.5)
    );
  auto x = [&](uint32_t k) { return window[2 * (k % n)]; };
  auto y = [&](uint32_t k) { return window[2 * (k % n) + 1]; };
  llvm::Value *outside = builder.getFalse();
  for (uint32_t axis = 0; axis < 2; axis++) {
    auto low = window[axis], high = window[axis];
    for (uint32_t k = 1; k < n; k++)
      low = min(low, window[2 * k + axis]), high = max(high, window[2 * k + axis]);
    outside = builder.CreateOr(outside, builder.CreateFCmpOLT(builder.CreateFAdd(center[axis], f(half)), low));
    outside = builder.CreateOr(outside, builder.CreateFCmpOGT(builder.CreateFSub(center[axis], f(half)), high));
  }
  llvm::Value *area = f(0);
  for (uint32_t k = 0; k < n; k++)
    area = builder.CreateFAdd(
        area, builder.CreateFSub(builder.CreateFMul(x(k), y(k + 1)), builder.CreateFMul(x(k + 1), y(k)))
    );
  auto inward = builder.CreateSelect(builder.CreateFCmpOGT(area, f(0)), f(1), f(-1));
  llvm::Value *inside = builder.CreateFCmpONE(area, f(0));
  for (uint32_t i = 0; i < n; i++) {
    auto a = builder.CreateFMul(builder.CreateFSub(y(i), y(i + 1)), inward);
    auto b = builder.CreateFMul(builder.CreateFSub(x(i + 1), x(i)), inward);
    // the edge's value at the center, against its most at any point of the square
    auto value = builder.CreateFAdd(
        builder.CreateFMul(a, builder.CreateFSub(center[0], x(i))), builder.CreateFMul(b, builder.CreateFSub(center[1], y(i)))
    );
    auto reach = builder.CreateFMul(builder.CreateFAdd(abs(a), abs(b)), f(half));
    outside = builder.CreateOr(outside, builder.CreateFCmpOLT(builder.CreateFAdd(value, reach), f(0)));
    inside = builder.CreateAnd(inside, builder.CreateFCmpOGE(builder.CreateFSub(value, reach), f(0)));
  }
  return {outside, inside};
}

// whether an aliased line covers the pixel at `position` (D3D11.3 3.4.3): it exits the pixel's diamond going from its
// first end to its second (`window`, x and y each, snapped to a 256th of a pixel). some point of the segment is in the
// diamond, |u| + |v| < 1/2 about the center with its lower edges and bottom corner and for a y-major line its right
// corner (v down), and the second end is not. in 256ths every coordinate is an integer, so this is exact in 64 bits:
// a point p/q of the segment is (ux q + p dx, vy q + p dy) / q. |u| + |v| is convex and piecewise linear along it, so
// its least value, and any boundary point the diamond has there, is at an end or where u or v is 0
static llvm::Value *
diamond_exit(llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, llvm::Value *position, llvm::Value *const *window) {
  using llvm::air::AIRBuilder;
  auto i64 = builder.getInt64Ty();
  auto n = [&](int64_t v) { return builder.getInt64(v); };
  auto fixed = [&](llvm::Value *v) { return builder.CreateFPToSI(builder.CreateFMul(v, air.getFloat(256)), i64); };
  auto abs = [&](llvm::Value *v) { return builder.CreateSelect(builder.CreateICmpSLT(v, n(0)), builder.CreateNeg(v), v); };
  llvm::Value *center[2];
  for (uint32_t axis = 0; axis < 2; axis++)
    center[axis] = builder.CreateAdd(
        builder.CreateMul(
            builder.CreateFPToSI(air.CreateFPUnOp(AIRBuilder::floor, builder.CreateExtractElement(position, axis), false), i64),
            n(256)
        ),
        n(128)
    );
  auto ax = fixed(window[0]), ay = fixed(window[1]);
  auto ux = builder.CreateSub(ax, center[0]), vy = builder.CreateSub(ay, center[1]);
  auto dx = builder.CreateSub(fixed(window[2]), ax), dy = builder.CreateSub(fixed(window[3]), ay);
  auto y_major = builder.CreateICmpSGT(abs(dy), abs(dx));
  auto inside = [&](llvm::Value *p, llvm::Value *q) {
    auto u = builder.CreateAdd(builder.CreateMul(ux, q), builder.CreateMul(p, dx));
    auto v = builder.CreateAdd(builder.CreateMul(vy, q), builder.CreateMul(p, dy));
    auto f = builder.CreateAdd(abs(u), abs(v)), half = builder.CreateMul(q, n(128));
    auto edge = builder.CreateOr(
        builder.CreateICmpSGT(v, n(0)),
        builder.CreateAnd(y_major, builder.CreateAnd(builder.CreateICmpEQ(v, n(0)), builder.CreateICmpSGT(u, n(0))))
    );
    return builder.CreateOr(builder.CreateICmpSLT(f, half), builder.CreateAnd(builder.CreateICmpEQ(f, half), edge));
  };
  llvm::Value *covered = inside(n(0), n(1));
  // where u, or v, is 0 along the segment, when it is: p/q in [0, 1]
  for (auto [s, d] : {std::pair{ux, dx}, std::pair{vy, dy}}) {
    auto negative = builder.CreateICmpSLT(d, n(0));
    auto p = builder.CreateSelect(negative, s, builder.CreateNeg(s)), q = abs(d);
    auto on = builder.CreateAnd(
        builder.CreateICmpNE(d, n(0)), builder.CreateAnd(builder.CreateICmpSGE(p, n(0)), builder.CreateICmpSLE(p, q))
    );
    covered = builder.CreateOr(covered, builder.CreateAnd(on, inside(p, builder.CreateSelect(on, q, n(1)))));
  }
  return builder.CreateAnd(covered, builder.CreateNot(inside(n(1), n(1))));
}

llvm::Error convert_dxbc_pixel_shader(
  SM50ShaderInternal *pShaderInternal, const char *name,
  llvm::LLVMContext &context, llvm::Module &module,
  SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs, bool loops_may_wait
) {
  using namespace microsoft;

  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);

  uint32_t max_input_register = pShaderInternal->max_input_register;
  uint32_t max_output_register = pShaderInternal->max_output_register;
  uint32_t pso_sample_mask = 0xffffffff;
  bool pso_dual_source_blending = false;
  bool pso_disable_depth_output = false;
  const uint32_t *pso_pixel_formats = nullptr;
  bool pso_alpha_to_coverage = false;
  bool early_tests = func_signature.EarlyFragmentTests();
  bool needs_ends = false;
  auto pixel = argument<SM50_SHADER_PSO_PIXEL_SHADER>(pArgs);
  auto pso_data = pixel ? &pixel->state : nullptr;
  // a target-independent rasterizer's samples, which the shader finds covered itself (forced_samples)
  uint32_t forced = 0;
  if (pso_data) {
    forced = pso_data->conservative ? pso_data->forced_samples : 0;
    pso_dual_source_blending = pso_data->dual_source_blending;
    pso_disable_depth_output = pso_data->disable_depth_output;
    pso_sample_mask = pso_data->sample_mask;
    pso_pixel_formats = pso_data->pixel_formats;
    pso_alpha_to_coverage = pso_data->alpha_to_coverage && (pShaderInternal->pso_valid_output_reg_mask & 1);
    // a loop that reads what this shader writes may wait for its own store
    needs_ends = !loops_may_wait &&
                 (pso_data->tests == SM50_PIXEL_TESTS_LATE_FOR_STORES || pso_data->tests == SM50_PIXEL_TESTS_ATOMIC_STORES) &&
                 std::ranges::any_of(shader_info->uavMap, [](auto &uav) {
                   return uav.second.written && uav.second.resource_type != shader::common::ResourceType::NonApplicable;
                 });
    if (pso_data->tests == SM50_PIXEL_TESTS_LATE || (needs_ends && pso_data->tests == SM50_PIXEL_TESTS_LATE_FOR_STORES))
      func_signature.UseLateFragmentTests();
  }
  auto options = common_arguments(pArgs);
  // SV_Barycentrics and per-vertex inputs need Metal 4's shading language, which macOS 15's Metal 3.2 does not load
  if ((options.flags & SM50_SHADER_FLAG_METAL32) &&
      (shader_info->use_barycentrics || shader_info->vertex_value_reg_mask))
    return llvm::make_error<UnsupportedFeature>("SV_Barycentrics and per-vertex inputs need Metal 4's shading language");
  auto rootsig = argument<SM50_SHADER_ROOT_SIGNATURE>(pArgs);

  std::vector<IREffect> prologue;
  std::vector<IRStep> epilogue;

  io_binding_map resource_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    sig_ctx.dual_source_blending = pso_dual_source_blending;
    // a shader's depth is ignored once the tests ran before it (D3D11.3 16.12.1)
    sig_ctx.disable_depth_output = pso_disable_depth_output || early_tests;
    sig_ctx.unorm24_depth = pso_data && pso_data->unorm24_depth;
    sig_ctx.pull_mode_reg_mask = shader_info->pull_mode_reg_mask;
    sig_ctx.pull_centroids = pso_sample_mask != 0xffffffff || forced;
    sig_ctx.barycentric_rows = pso_data && (pso_data->quad_lines || pso_data->conservative || pso_data->diamond_lines);
    if (pso_pixel_formats)
      memcpy(sig_ctx.pixel_formats, pso_pixel_formats, sizeof(sig_ctx.pixel_formats));
    for (auto &p : pShaderInternal->signature_handlers) {
      p(sig_ctx);
    }
  }
  // an unwritten o1 leaves the second blend source undefined (Vulkan, Dual-Source Blending); Metal refuses the
  // pipeline without one, so it is zero, as the epilogue starts every output
  if (pso_dual_source_blending && !(pShaderInternal->pso_valid_output_reg_mask & 2))
    func_signature.DefineOutput(air::OutputRenderTarget{.dual_source_blending = true, .index = 1, .type = air::msl_float4});
  if (pso_sample_mask != 0xffffffff || pso_alpha_to_coverage || (pso_data && (pso_data->clip_distances || pso_data->depth_bounds))) {
    auto assigned_index =
      func_signature.DefineOutput(air::OutputCoverageMask{});
    epilogue.push_back([=](struct context ctx, pvalue value) {
      auto &builder = ctx.builder;
      if (ctx.resource.coverage_mask_reg)
        return value;
      pvalue mask = builder.getInt32(ctx.pso_sample_mask);
      if (pso_alpha_to_coverage) {
        // o0.a of 0 or less, or NaN, covers no sample, 1 or more all n, and between them the nearest count of
        // samples (D3D11.3 17.18)
        auto alpha = ctx.resource.coverage_alpha;
        if (!alpha) {
          auto output = ctx.resource.output.ptr_float4;
          auto output_ty = ctx.resource.output.type_float4;
          auto o0 = builder.CreateLoad(
            output_ty->getArrayElementType(), builder.CreateConstInBoundsGEP2_32(output_ty, output, 0, 0)
          );
          alpha = builder.CreateExtractElement(o0, 3);
        }
        auto zero = llvm::ConstantFP::get(ctx.types._float, 0.0), one = llvm::ConstantFP::get(ctx.types._float, 1.0);
        alpha = builder.CreateSelect(builder.CreateFCmpOGT(alpha, zero), alpha, zero);
        alpha = builder.CreateSelect(builder.CreateFCmpOLT(alpha, one), alpha, one);
        auto samples = builder.CreateUIToFP(ctx.air.CreateGetNumSamples(), ctx.types._float);
        auto count = builder.CreateFPToUI(
          builder.CreateFAdd(builder.CreateFMul(alpha, samples), llvm::ConstantFP::get(ctx.types._float, 0.5)),
          builder.getInt64Ty()
        );
        auto coverage = builder.CreateSub(builder.CreateShl(builder.getInt64(1), count), builder.getInt64(1));
        mask = builder.CreateAnd(mask, builder.CreateTrunc(coverage, builder.getInt32Ty()));
      }
      if (ctx.resource.kept_samples)
        mask = builder.CreateAnd(mask, ctx.resource.kept_samples);
      return builder.CreateInsertValue(value, mask, {assigned_index});
    });
  }

  // variable rate shading, of a shader that is not run per pixel or sample whatever the rate
  bool coarse_shading =
      pso_data && pso_data->coarse_shading && !pShaderInternal->ps_fine_shading && !shader_info->pull_mode_reg_mask;

  std::optional<uint32_t> statistics;
  if (pso_data && pso_data->pipeline_statistics) {
    statistics = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .buffer_size = sizeof(uint64_t),
        .location_index = SM50_BINDING_INDEX_PIPELINE_STATISTICS,
        .array_size = 1,
        .memory_access = air::MemoryAccess::read_write,
        .address_space = air::AddressSpace::device,
        .type = air::msl_uint,
        .arg_name = "pipeline_statistics",
    });
  }
  // a shader runs once for its pixel (D3D11.3 16.2), but Metal runs one that writes memory, or has a sample index
  // input, once for each covered sample, each run given the pixel's coverage, and under multisampling keeps a run's
  // writes after its discard. the run of the first covered sample is the
  // shader's, unless the shader runs per sample itself, which its own sample index or an input at the sample tells.
  // where the tests come first, Metal has no run for a sample that fails them, though the pixel's coverage has it, so
  // the first is of those that pass (D3D11.3 16.12.1). SV_Coverage has the others too (16.3.2), and so has what a
  // centroid is taken from (3.5.5), the converter's and Metal's own, which moves with the coverage a function asks for:
  // a shader that reads one of these still loses the writes of a pixel whose first covered sample fails
  auto has_input = [&](air::Interpolation perspective, air::Interpolation no_perspective) {
    return std::ranges::any_of(func_signature.Inputs(), [=](auto &input) {
      auto in = std::get_if<air::InputFragmentStageIn>(&input);
      return in && (in->interpolation == perspective || in->interpolation == no_perspective);
    });
  };
  bool reads_coherent = std::any_of(shader_info->uavMap.begin(), shader_info->uavMap.end(), [](auto &uav) {
    return uav.second.global_coherent && uav.second.read &&
           uav.second.resource_type != shader::common::ResourceType::NonApplicable;
  });
  bool takes_centroids =
      shader_info->evaluates_centroid ||
      has_input(air::Interpolation::centroid_perspective, air::Interpolation::centroid_no_perspective);
  bool takes_samples = has_input(air::Interpolation::sample_perspective, air::Interpolation::sample_no_perspective);
  bool writes = std::any_of(shader_info->uavMap.begin(), shader_info->uavMap.end(), [](auto &uav) {
    return uav.second.written || uav.second.with_counter;
  });
  uint32_t sample = ~0u, coverage = ~0u;
  if (statistics || writes) {
    auto defined = func_signature.InputCount();
    sample = func_signature.DefineInput(air::InputSampleIndex{});
    if (sample >= defined && !takes_samples)
      coverage = func_signature.DefineInput(air::InputInputCoverage{});
    // one defined before the sample index is SV_Coverage's, or the centroid's of the position or of barycentrics
    // the lanes of a coarse pixel choose the one that writes in each sample's run, and two could with other samples
    bool post_depth = coverage == sample + 1 && func_signature.EarlyFragmentTests() && !takes_centroids &&
                      !(pso_data && pso_data->conservative) && !coarse_shading && !loops_may_wait;
    if (post_depth)
      func_signature.UsePostDepthCoverage();
    needs_ends |= post_depth;
  } else if (takes_samples && reads_coherent && !loops_may_wait) {
    // an input at the sample runs the shader for each sample without an index of it, which ReadPerSamplePass needs
    auto defined = func_signature.InputCount();
    needs_ends |= func_signature.DefineInput(air::InputSampleIndex{}) >= defined;
  }
  // D3D tests clip distances at each sample and never cuts the primitive (D3D11.3 15.4.1); Metal cuts it, and runs a
  // pixel on the cut once for each piece. a pipeline whose runs are seen gives the distances here as varyings
  uint32_t clips = pso_data ? pso_data->clip_distances : 0, input_coverage = ~0u;
  struct ClipDistance {
    uint32_t input;
    llvm::Value *tolerance = nullptr, *inclusive = nullptr;
  };
  llvm::SmallVector<ClipDistance> distances;
  for (uint32_t i = 0; i < clips; i++)
    distances.push_back({func_signature.DefineInput(air::InputFragmentStageIn{
        .user = clip_varying_name(i), .type = air::msl_float, .interpolation = air::Interpolation::center_perspective,
        .pull_mode = true
    })});
  if (clips || pso_sample_mask != 0xffffffff || forced)
    input_coverage = func_signature.DefineInput(air::InputInputCoverage{});
  // the cull distances' varyings, linear in the window (SM50_CULL_VARYING)
  std::vector<uint32_t> culls;
  for (uint32_t i = 0; pso_data && i < pso_data->cull_distances; i++)
    culls.push_back(func_signature.DefineInput(air::InputFragmentStageIn{
        .user = cull_varying_name(i), .type = air::msl_float, .interpolation = air::Interpolation::center_no_perspective,
        .pull_mode = false
    }));
  // and the depth a pipeline that clamps it would take, which a shader that may discard has to write itself: Metal
  // clamps what it interpolates past the depth range wrongly, and what it writes as it should (probe-depth-clamp.m),
  // unless the shader writes its own or its tests come first
  if (culls.size() && pso_data->cull_depth && !pso_disable_depth_output && !early_tests &&
      !std::ranges::any_of(func_signature.Outputs(), [](auto &output) {
        return std::holds_alternative<air::OutputDepth>(output);
      })) {
    auto position = func_signature.DefineInput(air::InputPosition{.interpolation = air::Interpolation::center_no_perspective});
    auto at = func_signature.DefineOutput(air::OutputDepth{air::DepthArgument::any});
    epilogue.push_back([=](struct context ctx, pvalue value) {
      return ctx.builder.CreateInsertValue(
          value, ctx.builder.CreateExtractElement(ctx.function->getArg(position), uint64_t(2)), {at}
      );
    });
  }

  // the depth bounds test of a GPU without one: the pixel's position, whether the draw tests, and the samples that pass
  uint32_t bounds_position = ~0u, bounds_enabled = ~0u, bounds_mask = ~0u;
  if (pso_data && pso_data->depth_bounds) {
    bounds_position =
        func_signature.DefineInput(air::InputPosition{.interpolation = air::Interpolation::center_no_perspective});
    bounds_enabled = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .buffer_size = 8,
        .location_index = SM50_BINDING_INDEX_DEPTH_BOUNDS,
        .array_size = 0,
        .memory_access = air::MemoryAccess::read,
        .address_space = air::AddressSpace::constant,
        .type = air::msl_uint2,
        .arg_name = "depth_bounds",
        .raster_order_group = {}
    });
    bounds_mask = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .buffer_size = {},
        .location_index = SM50_BINDING_INDEX_DEPTH_BOUNDS_SAMPLES,
        .array_size = 0,
        .memory_access = air::MemoryAccess::read,
        .address_space = air::AddressSpace::device,
        .type = air::msl_uint,
        .arg_name = "depth_bounds_samples",
        .raster_order_group = {}
    });
  }

  // conservative rasterization: the pixel's position, and the triangle the mesh stage passes on; the inputs it
  // interpolates over w, with that 1/w at each place they are interpolated (SM50_CONSERVATIVE_RCP_W), and the coverage,
  // of every sample
  uint32_t conservative_position = ~0u, conservative_window[SM50_CONSERVATIVE_VARYINGS],
           conservative_rcp_w[SM50_CONSERVATIVE_RCP_W], conservative_coverage = ~0u, diamond_depth = ~0u;
  std::vector<std::pair<uint32_t, uint32_t>> conservative_over_w; // an input, and where it is interpolated
  // a hull covers just the pixels the primitive touches: the shader tests them only for SV_InnerCoverage
  bool conservative_hull = pso_data && pso_data->conservative && pso_data->conservative_hull;
  bool conservative_test =
      pso_data && pso_data->conservative && (!conservative_hull || shader_info->use_inner_coverage || forced);
  // a diamond line's quadrilateral passes its inputs on as a conservative triangle does, and its snapped ends
  bool diamond = pso_data && pso_data->diamond_lines && !pso_data->conservative;
  // and a triangle drawn without a depth attachment its depth bias, where the shader reads z
  uint32_t bias_input = pso_data && pso_data->depth_bias && pShaderInternal->ps_position_mask & 4
                            ? func_signature.DefineInput(air::InputFragmentStageIn{
                                  .user = depth_bias_varying, .type = air::msl_float, .interpolation = air::Interpolation::flat
                              })
                            : ~0u;
  if (pso_data && (pso_data->conservative || diamond)) {
    auto &inputs = func_signature.Inputs();
    for (uint32_t i = 0; i < inputs.size(); i++) {
      if (auto in = std::get_if<air::InputFragmentStageIn>(&inputs[i])) {
        using air::Interpolation;
        uint32_t at = in->pull_mode                                              ? 3
                      : in->interpolation == Interpolation::center_perspective   ? 0
                      : in->interpolation == Interpolation::centroid_perspective ? 1
                      : in->interpolation == Interpolation::sample_perspective   ? 2
                                                                                 : ~0u;
        bool perspective = in->interpolation == Interpolation::center_perspective ||
                           in->interpolation == Interpolation::centroid_perspective ||
                           in->interpolation == Interpolation::sample_perspective;
        if (~at && perspective)
          conservative_over_w.push_back({i, at});
      }
      if (std::holds_alternative<air::InputInputCoverage>(inputs[i]))
        conservative_coverage = i;
    }
    const air::Interpolation rcp_w_at[SM50_CONSERVATIVE_RCP_W] = {
        air::Interpolation::center_no_perspective, air::Interpolation::centroid_no_perspective,
        air::Interpolation::sample_no_perspective, air::Interpolation::center_perspective
    };
    // only the 1/w the inputs need, the center's for the position: an input at the sample runs the shader once a
    // sample (MSL's sample_no_perspective), where D3D runs it once a pixel
    bool needed[SM50_CONSERVATIVE_RCP_W] = {true};
    for (auto [index, at] : conservative_over_w)
      needed[at] = true;
    for (uint32_t i = 0; i < SM50_CONSERVATIVE_RCP_W; i++)
      if (needed[i])
        conservative_rcp_w[i] = func_signature.DefineInput(air::InputFragmentStageIn{
            .user = "mullion_conservative" + std::to_string(SM50_CONSERVATIVE_VARYINGS + i),
            .type = air::msl_float,
            .interpolation = rcp_w_at[i],
            .pull_mode = i == 3
        });
    conservative_position =
        func_signature.DefineInput(air::InputPosition{.interpolation = air::Interpolation::center_no_perspective});
    for (uint32_t i = 0; (conservative_test && i < SM50_CONSERVATIVE_VARYINGS) || (diamond && i < 4); i++)
      conservative_window[i] = func_signature.DefineInput(air::InputFragmentStageIn{
          .user = "mullion_conservative" + std::to_string(i),
          .type = air::msl_float,
          .interpolation = air::Interpolation::flat,
          .pull_mode = false
      });
    // a diamond line's depth, which its position's z is not (ConservativeTriangle's depth)
    if (diamond)
      diamond_depth = func_signature.DefineInput(
          air::InputFragmentStageIn{
              .user = "mullion_conservative4",
              .type = air::msl_float,
              .interpolation = air::Interpolation::center_no_perspective
          }
      );
    // the depth, clamped to the viewport's range (D3D11.3 17.10): Metal clamps what a function that may discard
    // interpolates past it wrongly, and what one writes as it should (probe-depth-clamp.m). a hull's own pixels need
    // no discard, so only a shader that discards or writes memory itself writes it
    bool writes_depth = std::ranges::any_of(func_signature.Outputs(), [](auto &output) {
      return std::holds_alternative<air::OutputDepth>(output);
    });
    // every discard and coverage the converter adds counts: the depth bounds, the pipeline's sample mask,
    // alpha-to-coverage, clip distances tested per sample and coarse pixels
    bool clamps_wrongly = !conservative_hull || shader_info->discards || !shader_info->uavMap.empty() ||
                          pso_data->depth_bounds || pso_sample_mask != 0xffffffff || pso_alpha_to_coverage ||
                          pso_data->clip_distances || coarse_shading;
    if (!writes_depth && clamps_wrongly && !pso_disable_depth_output && !func_signature.EarlyFragmentTests()) {
      auto at = func_signature.DefineOutput(air::OutputDepth{air::DepthArgument::any});
      epilogue.push_back([=](struct context ctx, pvalue value) {
        auto depth = ~diamond_depth
                         ? ctx.function->getArg(diamond_depth)
                         : ctx.builder.CreateExtractElement(ctx.function->getArg(conservative_position), uint64_t(2));
        return ctx.builder.CreateInsertValue(value, depth, {at});
      });
    }
  }

  std::optional<CoarseShading> coarse;
  if (coarse_shading)
    coarse.emplace(func_signature, pso_data->shading_rate_varying);

  auto binding_map = setup_binding(shader_info, func_signature, module, D3D10_SB_PIXEL_SHADER, rootsig);
  if (!binding_map)
    return llvm::make_error<UnsupportedFeature>("invalid root signature or missing resource binding");

  std::array<uint32_t, 8> held;
  uint32_t logic_targets = pso_data && pso_data->blend.mode == SM50_BLEND_LOGIC
                               ? pso_data->blend.logic_targets & pShaderInternal->pso_valid_output_reg_mask
                               : 0;
  for (auto mask = logic_targets; mask; mask &= mask - 1) {
    auto rt = uint32_t(std::countr_zero(mask));
    held[rt] = func_signature.DefineInput(air::InputRenderTarget{rt, air::msl_uint4});
  }

  uint32_t pattern = ~0u;
  if (forced && pso_data->programmable_samples)
    pattern = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .location_index = SM50_BINDING_INDEX_DEPTH_RANGES,
        .array_size = 1,
        .memory_access = air::MemoryAccess::read,
        .address_space = air::AddressSpace::constant,
        .type = air::msl_float,
        .arg_name = "depth_ranges",
    });

  uint32_t view_idx = DefineViewInstance(func_signature, pArgs);
  auto [function, function_metadata] =
    func_signature.CreateFunction(name, context, module, 0, false);
  if (needs_ends)
    function->addFnAttr(llvm::air::kIfLoopsEnd);

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(options.flags, builder, nulldbg);
  LoadViewInstance(air, function, view_idx, false);

  setup_metal_version(module, options.flags);
  if (pso_data && pso_data->blend.mode == SM50_BLEND_PRECISE)
    module.getOrInsertNamedMetadata("air.compile_options")
        ->addOperand(llvm::MDTuple::get(context, {llvm::MDString::get(context, "air.compile.fast_math_disable")}));
  air.CenteredSamples = pso_data && pso_data->centered_samples;
  air.PairedSamples = pso_data ? pso_data->paired_samples : 0;
  air.ForcedSamples = forced;
  air.ProgrammedSamples = builder.getInt32(0);
  air.ProgrammedPattern = llvm::ConstantAggregateZero::get(types._int4);
  if (~pattern) {
    auto word = [&](uint32_t i) -> pvalue {
      return builder.CreateBitCast(
          builder.CreateLoad(
              types._float, builder.CreateConstGEP1_32(types._float, function->getArg(pattern), SM50_SAMPLE_PATTERN + i)
          ),
          types._int
      );
    };
    air.ProgrammedSamples = word(0);
    for (uint32_t i = 0; i < 4; i++)
      air.ProgrammedPattern = builder.CreateInsertElement(air.ProgrammedPattern, word(1 + i), uint64_t(i));
  }

  // On Apple8/M2 (AGX), air.simd_is_helper_thread() is not ordered against air.discard_fragment().
  // Track helper-lane state in an entry-block i1 alloca initialized before any prologue discards
  // (and before conservative_own capture) so CreateDiscard() updates it reliably.
  llvm::Value *helper_cov = nullptr;
  if (pShaderInternal->shader_info.discards) {
    auto inputs = func_signature.Inputs();
    for (size_t i = 0; i < inputs.size() && i < function->arg_size(); i++) {
      if (!std::holds_alternative<air::InputInputCoverage>(inputs[i]))
        continue;
      air.Helper = builder.CreateAlloca(builder.getInt1Ty());
      helper_cov = function->getArg(i);
      if (pso_sample_mask != 0xffffffff && !forced && !(pso_data && pso_data->single_raster_sample))
        helper_cov = builder.CreateAnd(helper_cov, builder.getInt32(pso_sample_mask));
      builder.CreateStore(builder.CreateICmpEQ(helper_cov, builder.getInt32(0)), air.Helper);
      break;
    }
  }

  // before the first discard, which clears it
  if (writes) {
    air.Live = builder.CreateAlloca(builder.getInt1Ty());
    builder.CreateStore(builder.getTrue(), air.Live);
  }

  // under a forced sample count the shader runs only where the sample mask has one of the targets' samples (D3D11.3
  // 3.5.6.2): a target-independent rasterizer's one, or with ForcedSampleCount 1 (single_raster_sample) the targets'
  // count. a pass without targets has no mask (3.5.6.4)
  if ((forced || (pso_data && pso_data->single_raster_sample)) && pso_sample_mask != 0xffffffff) {
    auto targets = forced ? builder.getInt32(1)
                          : builder.CreateSub(
                                builder.CreateShl(builder.getInt32(1), air.CreateGetNumSamples()), builder.getInt32(1)
                            );
    auto discard = llvm::BasicBlock::Create(context, "masked_discard", function, epilogue_bb);
    auto live = llvm::BasicBlock::Create(context, "masked_live", function, epilogue_bb);
    builder.CreateCondBr(
        builder.CreateICmpEQ(builder.CreateAnd(targets, pso_sample_mask), builder.getInt32(0)), discard, live
    );
    builder.SetInsertPoint(discard);
    air.CreateDiscard();
    // and does nothing more: Metal keeps a discarded run's memory writes under multisampling
    if (function->getReturnType()->isVoidTy())
      builder.CreateRetVoid();
    else
      builder.CreateRet(llvm::Constant::getNullValue(function->getReturnType()));
    builder.SetInsertPoint(live);
  }

  // a pixel of a primitive a cull distance culls is discarded before the shader does anything, the quad's derivatives
  // taken while all its threads run: one where a varying and both its derivatives are 0 (SM50_CULL_VARYING)
  if (culls.size()) {
    auto zero = llvm::ConstantFP::get(types._float, 0.0);
    llvm::Value *culled = builder.getFalse();
    for (auto index : culls) {
      auto in_front = function->getArg(index);
      auto behind = builder.CreateAnd(
          builder.CreateFCmpOEQ(in_front, zero),
          builder.CreateAnd(
              builder.CreateFCmpOEQ(air.CreateDerivative(in_front, false), zero),
              builder.CreateFCmpOEQ(air.CreateDerivative(in_front, true), zero)
          )
      );
      culled = builder.CreateOr(culled, behind);
    }
    auto discard = llvm::BasicBlock::Create(context, "cull_discard", function, epilogue_bb);
    auto live = llvm::BasicBlock::Create(context, "cull_live", function, epilogue_bb);
    builder.CreateCondBr(culled, discard, live);
    builder.SetInsertPoint(discard);
    air.CreateDiscard();
    // and does nothing more: Metal keeps a discarded run's memory writes under multisampling
    if (function->getReturnType()->isVoidTy())
      builder.CreateRetVoid();
    else
      builder.CreateRet(llvm::Constant::getNullValue(function->getReturnType()));
    builder.SetInsertPoint(live);
  }

  std::vector<std::pair<llvm::Argument *, llvm::Value *>> conservative_inputs;
  llvm::SmallPtrSet<llvm::Instruction *, 32> conservative_own;
  if (conservative_position != ~0u) {
    pvalue window[SM50_CONSERVATIVE_VARYINGS];
    for (uint32_t i = 0; (conservative_test && i < SM50_CONSERVATIVE_VARYINGS) || (diamond && i < 4); i++)
      window[i] = function->getArg(conservative_window[i]);
    auto position = function->getArg(conservative_position);
    // what reads the inputs gets them divided by the 1/w Metal interpolates with them, and the position's w over it
    auto rcp_w = [&](uint32_t at) { return function->getArg(conservative_rcp_w[at]); };
    for (auto [index, at] : conservative_over_w) {
      auto input = function->getArg(index);
      if (at == 3)
        continue; // at each evaluation instead
      auto vector = llvm::dyn_cast<llvm::FixedVectorType>(input->getType());
      conservative_inputs.push_back(
          {input, builder.CreateFDiv(
                      input, vector ? builder.CreateVectorSplat(vector->getNumElements(), rcp_w(at)) : rcp_w(at)
                  )}
      );
    }
    auto adjusted = builder.CreateInsertElement(
        position, builder.CreateFMul(builder.CreateExtractElement(position, uint64_t(3)), rcp_w(0)), uint64_t(3)
    );
    if (~diamond_depth)
      adjusted = builder.CreateInsertElement(adjusted, function->getArg(diamond_depth), uint64_t(2));
    conservative_inputs.push_back({position, adjusted});
    // the forced pattern's samples in the polygon (D3D11.3 3.5.6.2), a pixel of none no candidate for the shader
    if (forced) {
      pvalue corner[SM50_CONSERVATIVE_CORNERS];
      for (uint32_t k = 0; k < SM50_CONSERVATIVE_CORNERS; k++)
        corner[k] = builder.CreateInsertElement(
            builder.CreateInsertElement(llvm::UndefValue::get(types._float2), window[2 * k], uint64_t(0)), window[2 * k + 1],
            uint64_t(1)
        );
      auto covered = builder.CreateCall(
          module.getOrInsertFunction(
              "mullion.forced_coverage.i32",
              llvm::FunctionType::get(
                  builder.getInt32Ty(), {types._float2, types._float2, types._float2, types._float2, types._float2,
                                         types._float2, types._int, types._int, types._int4},
                  false
              )
          ),
          {builder.CreateShuffleVector(position, {0, 1}), corner[0], corner[1], corner[2], corner[3], corner[4],
           builder.getInt32(forced), air.ProgrammedSamples, air.ProgrammedPattern}
      );
      auto discard = llvm::BasicBlock::Create(context, "forced_discard", function, epilogue_bb);
      auto live = llvm::BasicBlock::Create(context, "forced_live", function, epilogue_bb);
      builder.CreateCondBr(builder.CreateICmpEQ(covered, builder.getInt32(0)), discard, live);
      builder.SetInsertPoint(discard);
      air.CreateDiscard();
      builder.CreateBr(live);
      builder.SetInsertPoint(live);
      conservative_inputs.push_back({function->getArg(input_coverage), covered});
    } else if (~conservative_coverage) {
      // a covered pixel has all its samples (D3D11.3 15.17.5), and each run of a shader at sample frequency is given
      // them all (16.3.2), where Metal gives one that writes memory, which it runs once a sample, that sample's alone
      auto all =
          builder.CreateSub(builder.CreateShl(builder.getInt32(1), air.CreateGetNumSamples()), builder.getInt32(1));
      conservative_inputs.push_back({function->getArg(conservative_coverage), all});
    }
    if (diamond) {
      auto discard = llvm::BasicBlock::Create(context, "diamond_discard", function, epilogue_bb);
      auto live = llvm::BasicBlock::Create(context, "diamond_live", function, epilogue_bb);
      builder.CreateCondBr(diamond_exit(builder, air, position, window), live, discard);
      builder.SetInsertPoint(discard);
      air.CreateDiscard();
      builder.CreateBr(live);
      builder.SetInsertPoint(live);
    }
    if (conservative_test && !forced) {
      auto [culled, inside] = conservative_overlap(builder, air, position, window);
      resource_map.inner_coverage = builder.CreateZExt(inside, builder.getInt32Ty());
      if (!conservative_hull) {
        auto discard = llvm::BasicBlock::Create(context, "conservative_discard", function, epilogue_bb);
        auto live = llvm::BasicBlock::Create(context, "conservative_live", function, epilogue_bb);
        builder.CreateCondBr(culled, discard, live);
        builder.SetInsertPoint(discard);
        air.CreateDiscard();
        builder.CreateBr(live);
        builder.SetInsertPoint(live);
      }
    }
    for (auto &block : *function)
      for (auto &instruction : block)
        conservative_own.insert(&instruction);
  }

  // the covered samples inside every clip plane
  llvm::Value *kept = nullptr;
  if (clips) {
    auto zero = air.getFloat(0);
    if (forced) {
      // the expanded triangle carries distance/w with vertex w = 1. a clipped edge owns ties
      // when the plane rises rightward, or down for a horizontal edge (D3D11.3 3.4.2.1).
      // bound interpolation noise by half a 1/256 pixel snap along each axis.
      constexpr float step = 0.25f, snap = 1.0f / 256;
      auto right = air.getFloat2(0.5f + step, 0.5f), down = air.getFloat2(0.5f, 0.5f + step);
      auto abs = [&](llvm::Value *v) { return air.CreateFPUnOp(llvm::air::AIRBuilder::fabs, v, false); };
      for (auto &d : distances) {
        auto arg = function->getArg(d.input);
        auto center = air.CreateInterpolateAtOffset(arg, air.getFloat2(0.5f, 0.5f), true);
        auto dx = builder.CreateFSub(air.CreateInterpolateAtOffset(arg, right, true), center);
        auto dy = builder.CreateFSub(air.CreateInterpolateAtOffset(arg, down, true), center);
        auto slope = builder.CreateFAdd(abs(dx), abs(dy));
        auto finite = builder.CreateFCmpOLT(slope, air.getFloat(std::numeric_limits<float>::infinity()));
        auto top = builder.CreateAnd(builder.CreateFCmpOEQ(dx, zero), builder.CreateFCmpOGE(dy, zero));
        d.inclusive = builder.CreateOr(builder.CreateNot(finite), builder.CreateOr(builder.CreateFCmpOGT(dx, zero), top));
        d.tolerance = builder.CreateSelect(finite, builder.CreateFMul(slope, air.getFloat(snap / (2 * step))), zero);
      }
    }
    auto head = builder.GetInsertBlock(), test = llvm::BasicBlock::Create(context, "clip", function, epilogue_bb),
         loop = llvm::BasicBlock::Create(context, "clip_sample", function, epilogue_bb);
    auto clipped = llvm::BasicBlock::Create(context, "clipped", function, epilogue_bb);
    builder.CreateBr(test);
    builder.SetInsertPoint(test);
    auto rest = builder.CreatePHI(builder.getInt32Ty(), 2), mask = builder.CreatePHI(builder.getInt32Ty(), 2);
    builder.CreateCondBr(builder.CreateICmpNE(rest, builder.getInt32(0)), loop, clipped);
    builder.SetInsertPoint(loop);
    auto ctz = module.getOrInsertFunction(
        "air.ctz.i32", llvm::FunctionType::get(builder.getInt32Ty(), {builder.getInt32Ty(), builder.getInt1Ty()}, false)
    );
    auto at = builder.CreateCall(ctz, {rest, builder.getFalse()});
    llvm::Value *in = builder.getTrue();
    for (const auto &d : distances) {
      auto value = air.CreateInterpolateAtSample(function->getArg(d.input), at, true);
      auto inside = builder.CreateFCmpOGE(value, forced ? builder.CreateFNeg(d.tolerance) : zero);
      if (forced)
        inside = builder.CreateSelect(d.inclusive, inside, builder.CreateFCmpOGT(value, d.tolerance));
      in = builder.CreateAnd(in, inside);
    }
    rest->addIncoming(function->getArg(input_coverage), head);
    rest->addIncoming(builder.CreateAnd(rest, builder.CreateSub(rest, builder.getInt32(1))), loop);
    mask->addIncoming(builder.getInt32(0), head);
    mask->addIncoming(builder.CreateOr(mask, builder.CreateShl(builder.CreateZExt(in, builder.getInt32Ty()), at)), loop);
    builder.CreateBr(test);
    builder.SetInsertPoint(clipped);
    kept = mask;
    // a forced sample a distance clips is not the primitive's, nor a pixel of none a candidate (D3D11.3 3.5.6.2)
    if (forced) {
      auto discard = llvm::BasicBlock::Create(context, "forced_clip_discard", function, epilogue_bb);
      auto live = llvm::BasicBlock::Create(context, "forced_clip_live", function, epilogue_bb);
      builder.CreateCondBr(builder.CreateICmpEQ(kept, builder.getInt32(0)), discard, live);
      builder.SetInsertPoint(discard);
      air.CreateDiscard();
      builder.CreateBr(live);
      builder.SetInsertPoint(live);
    }
  }
  // the samples in the depth bounds, all where the draw does not test them. a shader whose tests come first is
  // discarded for a pixel of none before anything else; one whose tests follow it runs, and keeps its memory writes
  // (DepthBoundsTest)
  llvm::Value *bounded = nullptr;
  if (bounds_position != ~0u) {
    auto words = builder.CreateLoad(llvm::FixedVectorType::get(builder.getInt32Ty(), 2), function->getArg(bounds_enabled));
    auto enabled = builder.CreateICmpNE(builder.CreateExtractElement(words, uint64_t(0)), builder.getInt32(0));
    auto position = function->getArg(bounds_position);
    auto x = builder.CreateFPToUI(builder.CreateExtractElement(position, uint64_t(0)), builder.getInt32Ty());
    auto y = builder.CreateFPToUI(builder.CreateExtractElement(position, uint64_t(1)), builder.getInt32Ty());
    auto head = builder.GetInsertBlock();
    auto test = llvm::BasicBlock::Create(context, "depth_bounds", function, epilogue_bb);
    auto tested = llvm::BasicBlock::Create(context, "depth_bounds_tested", function, epilogue_bb);
    builder.CreateCondBr(enabled, test, tested);
    builder.SetInsertPoint(test);
    auto at = builder.CreateAdd(builder.CreateMul(y, builder.CreateExtractElement(words, uint64_t(1))), x);
    auto bytes = function->getArg(bounds_mask);
    auto samples = builder.CreateZExt(
        builder.CreateLoad(builder.getInt8Ty(), builder.CreateGEP(builder.getInt8Ty(), bytes, {at})), builder.getInt32Ty()
    );
    auto from = test;
    if (early_tests) {
      auto discard = llvm::BasicBlock::Create(context, "depth_bounds_discard", function, tested);
      from = llvm::BasicBlock::Create(context, "depth_bounds_some", function, tested);
      builder.CreateCondBr(builder.CreateICmpEQ(samples, builder.getInt32(0)), discard, from);
      builder.SetInsertPoint(discard);
      air.CreateDiscard();
      builder.CreateBr(from);
      builder.SetInsertPoint(from);
    }
    builder.CreateBr(tested);
    builder.SetInsertPoint(tested);
    auto phi = builder.CreatePHI(builder.getInt32Ty(), 2);
    phi->addIncoming(builder.getInt32(~0u), head);
    phi->addIncoming(samples, from);
    bounded = phi;
  }
  // the centroid of the forced samples takes no account of the sample mask, which is the target's (D3D11.3 3.5.6.2)
  if (pso_sample_mask != 0xffffffff || forced) {
    air.CentroidCoverage = kept ? kept : function->getArg(input_coverage);
    air.CentroidMask = builder.getInt32(forced ? ~0u : pso_sample_mask);
  }
  // and SV_Coverage has them, but the target's one sample is written by any run not discarded
  llvm::Value *coverage_kept = kept;
  if (forced)
    kept = nullptr;
  resource_map.kept_samples = kept && bounded ? builder.CreateAnd(kept, bounded) : kept ? kept : bounded;
  if (air.Helper && resource_map.kept_samples) {
    auto was_helper = builder.CreateLoad(builder.getInt1Ty(), air.Helper);
    auto remaining = builder.CreateAnd(helper_cov, resource_map.kept_samples);
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(remaining))
      conservative_own.insert(inst);
    builder.CreateStore(builder.CreateOr(was_helper, builder.CreateICmpEQ(remaining, builder.getInt32(0))), air.Helper);
  }

  // whether this run is the one of the first of these covered samples, and of one of them
  auto first = [&](llvm::Value *samples) {
    llvm::Value *counts = builder.getTrue();
    if (coverage != ~0u) {
      auto before = builder.CreateSub(builder.CreateShl(builder.getInt32(1), function->getArg(sample)), builder.getInt32(1));
      counts = builder.CreateICmpEQ(builder.CreateAnd(samples ? samples : function->getArg(coverage), before), builder.getInt32(0));
    }
    if (samples && sample != ~0u)
      counts = builder.CreateAnd(counts, builder.CreateTrunc(builder.CreateLShr(samples, function->getArg(sample)), builder.getInt1Ty()));
    return counts;
  };
  // a run counts and writes for a kept sample only
  llvm::Value *samples = kept;
  // of the sample mask's, which Metal applies only after the run; a target-independent rasterizer's was applied above
  if (pso_sample_mask != 0xffffffff && !forced && !pso_data->single_raster_sample)
    samples = builder.CreateAnd(kept ? kept : function->getArg(input_coverage), pso_sample_mask);
  // and one in the depth bounds, where they are tested before it (DepthBoundsTest)
  if (bounded && early_tests) {
    llvm::Value *covered = samples ? samples : coverage != ~0u ? function->getArg(coverage) : nullptr;
    samples = covered ? builder.CreateAnd(covered, bounded) : bounded;
  }
  llvm::Value *counts = first(samples);
  if (writes) {
    counts = builder.CreateAnd(counts, builder.CreateLoad(builder.getInt1Ty(), air.Live));
    builder.CreateStore(counts, air.Live);
  }
  // a coarse pixel's leader alone counts and writes (CoarseShading)
  if (coarse)
    coarse->Enter(function, builder, air, resource_map);
  resource_map.input = alloca_registers(builder, types._int4, types._float4, max_input_register);
  resource_map.input_element_count = max_input_register;
  resource_map.output = alloca_registers(builder, types._int4, types._float4, max_output_register, true);
  resource_map.output_element_count = max_output_register;

  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, air);

  if (statistics) {
    // D3D11.3 20.4.7 counts executions even when an output depth fails the test. one lane adds for its group
    auto call = [&](const char *name, llvm::Type *type, llvm::ArrayRef<llvm::Value *> args) {
      return builder.CreateCall(
          module.getOrInsertFunction(
              name, llvm::FunctionType::get(type, args.empty() ? llvm::ArrayRef<llvm::Type *>() : type, false),
              llvm::AttributeList::get(context, {{~0U, llvm::Attribute::get(context, llvm::Attribute::Convergent)}})
          ),
          args
      );
    };
    counts = builder.CreateAnd(counts, builder.CreateNot(call("air.simd_is_helper_thread", builder.getInt1Ty(), {})));
    // Metal does a SIMD-group function once for all samples if its operand is the same for each, and then the lane that
    // adds may be one without a run for the sample. sample_id >> 8 is always 0
    llvm::Value *run = builder.CreateAdd(
        builder.CreateZExt(counts, builder.getInt32Ty()), builder.CreateLShr(function->getArg(sample), 8)
    );
    auto runs = call("air.simd_sum.u.i32", builder.getInt32Ty(), run);
    auto before = call("air.simd_prefix_exclusive_sum.u.i32", builder.getInt32Ty(), run);
    auto add = llvm::BasicBlock::Create(context, "count_runs", function, epilogue_bb);
    auto counted = llvm::BasicBlock::Create(context, "counted_runs", function, epilogue_bb);
    builder.CreateCondBr(builder.CreateAnd(counts, builder.CreateICmpEQ(before, builder.getInt32(0))), add, counted);
    builder.SetInsertPoint(add);
    auto counter = function->getArg(*statistics);
    auto low = air.CreateAtomicRMW(llvm::AtomicRMWInst::Add, counter, runs);
    air.CreateAtomicRMW(
        llvm::AtomicRMWInst::Add, builder.CreateConstGEP1_32(builder.getInt32Ty(), counter, 1),
        builder.CreateZExt(builder.CreateICmpULT(builder.CreateAdd(low, runs), runs), builder.getInt32Ty())
    );
    builder.CreateBr(counted);
    builder.SetInsertPoint(counted);
  }

  auto ctx = make_context(builder, air, *binding_map, function, resource_map, types, *pShaderInternal, options);
  ctx.pso_sample_mask = pso_sample_mask;
  ctx.pso_single_raster_sample = pso_data && pso_data->single_raster_sample;
  ctx.pso_forced_samples = forced != 0;
  ctx.pso_early_stores = needs_ends && pso_data && pso_data->tests == SM50_PIXEL_TESTS_ATOMIC_STORES;

  for (auto &effect : prologue)
    effect(ctx);
  // the triangle's depth bias in SV_Position's z
  if (bias_input != ~0u) {
    auto at = builder.CreateGEP(
        llvm::ArrayType::get(types._float4, max_input_register), resource_map.input.ptr_float4,
        {builder.getInt32(0), builder.getInt32(pShaderInternal->ps_position_reg)}
    );
    auto position = builder.CreateLoad(types._float4, at);
    auto z = builder.CreateFAdd(builder.CreateExtractElement(position, 2), function->getArg(bias_input));
    builder.CreateStore(builder.CreateInsertElement(position, z, 2), at);
  }
  // SV_Coverage is the samples kept
  if (coverage_kept && resource_map.coverage_mask_arg)
    resource_map.coverage_mask_arg = coverage_kept;
  if (auto err = convert_body(pShaderInternal->entry(), ctx, epilogue_bb))
    return err;
  if (coarse)
    coarse->Leave(builder, air, resource_map);
  // coverage uses o0.a before the logic op (D3D11.3 17.18)
  if (pso_alpha_to_coverage && (logic_targets & 1))
    resource_map.coverage_alpha = builder.CreateExtractElement(
      builder.CreateLoad(
        types._float4, builder.CreateConstInBoundsGEP2_32(
                         llvm::ArrayType::get(types._float4, max_output_register), resource_map.output.ptr_float4, 0, 0
                       )
      ),
      3
    );
  for (auto mask = logic_targets; mask; mask &= mask - 1) {
    auto rt = uint32_t(std::countr_zero(mask));
    logic_output(ctx, pso_data->blend, rt, function->getArg(held[rt]), pso_data->pixel_formats[rt]);
  }
  auto value = run_epilogue(ctx, epilogue);
  if (value == nullptr) {
    builder.CreateRetVoid();
  } else {
    builder.CreateRet(value);
  }
  if (coarse)
    coarse->Finish();
  FinishFeedbackLanes(module);
  // the shader reads the conservative rasterizer's inputs, and divides what it evaluates of one over w by 1/w's there
  for (auto [input, value] : conservative_inputs)
    input->replaceUsesWithIf(value, [&](llvm::Use &use) {
      auto user = llvm::dyn_cast<llvm::Instruction>(use.getUser());
      return user && !conservative_own.contains(user);
    });
  for (auto [index, at] : conservative_over_w) {
    if (at != 3)
      continue;
    std::vector<llvm::CallInst *> evaluations;
    for (auto user : function->getArg(index)->users())
      if (auto call = llvm::dyn_cast<llvm::CallInst>(user);
          call && call->getCalledFunction() && call->getCalledFunction()->getName().starts_with("air.interpolate_"))
        evaluations.push_back(call);
    for (auto call : evaluations) {
      auto rcp_w = llvm::cast<llvm::CallInst>(call->clone());
      rcp_w->setArgOperand(0, function->getArg(conservative_rcp_w[3]));
      rcp_w->insertAfter(call);
      builder.SetInsertPoint(rcp_w->getNextNode());
      auto divided = builder.CreateFDiv(call, rcp_w);
      call->replaceUsesWithIf(divided, [&](llvm::Use &use) { return use.getUser() != divided; });
    }
  }
  // the registers' allocas made after the clip and depth bounds tests split the entry block go back to it, where SROA
  // promotes them
  for (auto &block : *function)
    if (&block != entry_bb)
      for (auto &instruction : llvm::make_early_inc_range(block))
        if (auto alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
            alloca && llvm::isa<llvm::ConstantInt>(alloca->getArraySize()))
          alloca->moveBefore(entry_bb->getFirstInsertionPt());

  if (air.Live)
    gate_writes(*function, air.Live);
  module.getOrInsertNamedMetadata("air.fragment")
    ->addOperand(function_metadata);

  return llvm::Error::success();
};

// the indices of what run_resident_groups reads or replaces
struct ResidentGroupInputs {
  uint32_t groups, worker, workers, local, thread;
};

static ResidentGroupInputs
define_resident_groups(air::FunctionSignatureBuilder &signature) {
  return {
    .groups = signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = 3 * sizeof(uint32_t),
      .location_index = SM50_BINDING_INDEX_DISPATCH_GROUPS,
      .array_size = 1,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = air::msl_uint,
      .arg_name = "dispatch_groups",
    }),
    .worker = signature.DefineInput(air::InputThreadgroupPositionInGrid{}),
    .workers = signature.DefineInput(air::InputThreadgroupsPerGrid{}),
    .local = signature.DefineInput(air::InputThreadPositionInThreadgroup{}),
    .thread = signature.DefineInput(air::InputThreadPositionInGrid{}),
  };
}

// the kernel of a dispatch whose groups wait for one another (SM50_SHADER_FLAG_RESIDENT_GROUPS): the dispatch goes in
// rounds of `workers` groups, and each threadgroup runs `group` for one of every round. so a group may wait for any of
// its own round and of those before it, and the GPU reads how many groups there are
static void
run_resident_groups(
  llvm::Function *kernel, llvm::Function *group, const ResidentGroupInputs &inputs, const uint32_t (&group_size)[3]
) {
  auto &context = kernel->getContext();
  auto entry_bb = llvm::BasicBlock::Create(context, "entry", kernel);
  auto group_bb = llvm::BasicBlock::Create(context, "group", kernel);
  auto next_bb = llvm::BasicBlock::Create(context, "next", kernel);
  auto exit_bb = llvm::BasicBlock::Create(context, "exit", kernel);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(builder, nulldbg);
  auto uint = builder.getInt32Ty();

  std::array<llvm::Value *, 3> groups;
  for (unsigned i = 0; i < 3; i++)
    groups[i] = builder.CreateLoad(uint, builder.CreateConstGEP1_32(uint, kernel->getArg(inputs.groups), i));
  auto worker = builder.CreateExtractElement(kernel->getArg(inputs.worker), uint64_t(0));
  auto workers = builder.CreateExtractElement(kernel->getArg(inputs.workers), uint64_t(0));
  // the group `step` after `at`, x first. a dispatch may have more groups than 32 bits count
  auto after = [&](std::array<llvm::Value *, 3> at, llvm::Value *step) {
    at[0] = builder.CreateAdd(at[0], step);
    for (unsigned i = 0; i < 2; i++) {
      at[i + 1] = builder.CreateAdd(at[i + 1], builder.CreateUDiv(at[i], groups[i]));
      at[i] = builder.CreateURem(at[i], groups[i]);
    }
    return at;
  };
  // a worker's place in the round moves on by the golden section of a round (Weyl's sequence): in the same place each
  // time it would have all of a costly column where a round is a whole number of the grid's rows. odd, so never zero
  auto wide = builder.getInt64Ty();
  auto turn = builder.CreateOr(
    builder.CreateTrunc(
      builder.CreateLShr(builder.CreateMul(builder.CreateZExt(workers, wide), builder.getInt64(0x9E3779B9)), 32), uint
    ),
    1
  );
  // there are no more workers than groups, so each has a first one
  auto first = after({builder.getInt32(0), builder.getInt32(0), builder.getInt32(0)}, worker);
  builder.CreateBr(group_bb);

  builder.SetInsertPoint(group_bb);
  std::array<llvm::PHINode *, 3> at;
  for (unsigned i = 0; i < 3; i++) {
    at[i] = builder.CreatePHI(uint, 2);
    at[i]->addIncoming(first[i], entry_bb);
  }
  auto place = builder.CreatePHI(uint, 2);
  place->addIncoming(worker, entry_bb);
  llvm::Value *group_id = llvm::PoisonValue::get(llvm::FixedVectorType::get(uint, 3));
  for (unsigned i = 0; i < 3; i++)
    group_id = builder.CreateInsertElement(group_id, at[i], i);
  llvm::SmallVector<llvm::Value *> arguments;
  for (auto &argument : kernel->args())
    arguments.push_back(&argument);
  arguments[inputs.worker] = group_id;
  arguments[inputs.thread] = builder.CreateAdd(
    builder.CreateMul(group_id, llvm::ConstantDataVector::get(context, llvm::ArrayRef<uint32_t>(group_size))),
    kernel->getArg(inputs.local)
  );
  builder.CreateCall(group, arguments);
  auto turned = builder.CreateAdd(place, turn);
  auto wraps = builder.CreateICmpUGE(turned, workers);
  auto next_place = builder.CreateSelect(wraps, builder.CreateSub(turned, workers), turned);
  auto next = after({at[0], at[1], at[2]}, builder.CreateSelect(wraps, turn, builder.CreateAdd(workers, turn)));
  builder.CreateCondBr(builder.CreateICmpULT(next[2], groups[2]), next_bb, exit_bb);

  builder.SetInsertPoint(next_bb);
  // the threads of a group are done with its groupshared memory before the next group's use it
  if (llvm::any_of(kernel->getParent()->globals(), [](auto &global) {
        return global.getAddressSpace() == uint32_t(air::AddressSpace::threadgroup);
      }))
    air.CreateBarrier(llvm::air::MemFlags::Threadgroup);
  builder.CreateBr(group_bb);
  for (unsigned i = 0; i < 3; i++)
    at[i]->addIncoming(next[i], next_bb);
  place->addIncoming(next_place, next_bb);

  builder.SetInsertPoint(exit_bb);
  builder.CreateRetVoid();
}

llvm::Error convert_dxbc_compute_shader(
  SM50ShaderInternal *pShaderInternal, const char *name,
  llvm::LLVMContext &context, llvm::Module &module,
  SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  using namespace microsoft;

  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);

  auto options = common_arguments(pArgs);
  // Apple's compiler on the M5 Ultra (macOS 27.3) aborts on a device-coherent texture access in Metal 4's AIR, and
  // builds the same module as Metal 3.2's (#238): a kernel that reads or writes a globally coherent texture says
  // Metal 3.2. decided before any code is made, since code takes the forms of its module's version
  const bool coherent_texture = llvm::any_of(shader_info->uavMap, [](auto &uav) {
    return uav.second.global_coherent && (uav.second.read || uav.second.written) &&
           uav.second.resource_type != shader::common::ResourceType::NonApplicable;
  });
  auto rootsig = argument<SM50_SHADER_ROOT_SIGNATURE>(pArgs);

  std::vector<IREffect> prologue;
  std::vector<IRStep> epilogue;

  io_binding_map resource_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    for (auto &p : pShaderInternal->signature_handlers) {
      p(sig_ctx);
    }
  }

  auto binding_map = setup_binding(shader_info, func_signature, module, D3D11_SB_COMPUTE_SHADER, rootsig);
  if (!binding_map)
    return llvm::make_error<UnsupportedFeature>("invalid root signature or missing resource binding");
  setup_tgsm(shader_info, resource_map, types, module);

  std::optional<ResidentGroupInputs> resident_groups;
  if (options.flags & SM50_SHADER_FLAG_RESIDENT_GROUPS)
    resident_groups = define_resident_groups(func_signature);
  auto [kernel, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);
  auto function = kernel;
  if (resident_groups) {
    function = llvm::Function::Create(
      kernel->getFunctionType(), llvm::GlobalValue::InternalLinkage, kResidentGroup, module
    );
    function->setConvergent();
  }
  if (options.flags & SM50_SHADER_FLAG_GUARD_CBUFFER_LOADS)
    function->addFnAttr("mullion.guard-cbuffer-loads");

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(options.flags, builder, nulldbg);

  setup_metal_version(module, options.flags, coherent_texture);
  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, air);

  auto ctx = make_context(builder, air, *binding_map, function, resource_map, types, *pShaderInternal, options);

  for (auto &effect : prologue)
    effect(ctx);
  if (auto err = convert_body(pShaderInternal->entry(), ctx, epilogue_bb))
    return err;

  run_epilogue(ctx, epilogue);
  builder.CreateRetVoid();

  if (resident_groups)
    run_resident_groups(kernel, function, *resident_groups, pShaderInternal->threadgroup_size);
  module.getOrInsertNamedMetadata("air.kernel")->addOperand(function_metadata);

  return llvm::Error::success();
};

llvm::Error convert_dxbc_vertex_shader(
  SM50ShaderInternal *pShaderInternal, const char *name,
  llvm::LLVMContext &context, llvm::Module &module,
  SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  using namespace microsoft;

  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);

  uint32_t max_input_register = pShaderInternal->max_input_register;
  uint32_t max_output_register = pShaderInternal->max_output_register;
  auto ia_layout = argument<SM50_SHADER_IA_INPUT_LAYOUT>(pArgs);
  auto gs_passthrough = argument<SM50_SHADER_GS_PASS_THROUGH>(pArgs);
  bool rasterization_disabled = gs_passthrough && gs_passthrough->RasterizationDisabled;
  auto options = common_arguments(pArgs);
  auto rootsig = argument<SM50_SHADER_ROOT_SIGNATURE>(pArgs);

  std::vector<IREffect> prologue;
  std::vector<IRStep> epilogue;

  io_binding_map resource_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    sig_ctx.ia_layout = ia_layout;
    sig_ctx.skip_vertex_output = rasterization_disabled;
    for (auto &p : pShaderInternal->signature_handlers) {
      p(sig_ctx);
    }

    for (auto& out : pShaderInternal->output_signature) {
      if(out.isSystemValue()) continue;
      auto types = pShaderInternal->register_types(out.reg(), out.componentType());
      for (unsigned c = 0; c < 4; c++)
        func_signature.DefineOutput(air::OutputVertex{.user = varying_name(out.reg(), c), .type = varying_type(types[c])});
    }
  }
  uint32_t vertex_idx = func_signature.DefineInput(air::InputVertexID{});
  bool bound_base = options.flags & SM50_SHADER_FLAG_BOUND_VERTEX_BASE;
  uint32_t base_vertex_idx = ~0u;
  bool index_view = ia_layout && ia_layout->index_buffer_format == SM50_INDEX_BUFFER_FORMAT_VIEW;
  std::optional<PulledDraw> draw;
  if (index_view)
    draw.emplace(func_signature, types, ia_layout->index_buffer_format);
  else if (bound_base)
    base_vertex_idx = func_signature.DefineInput(
        air::ArgumentBindingBuffer{
            .buffer_size = sizeof(uint32_t),
            .location_index = SM50_BINDING_INDEX_DRAW_ARGUMENTS,
            .array_size = 1,
            .memory_access = air::MemoryAccess::read,
            .address_space = air::AddressSpace::constant,
            .type = air::msl_uint,
            .arg_name = "vertex_base",
        }
    );
  else
    base_vertex_idx = func_signature.DefineInput(air::InputBaseVertex{});
  uint32_t instance_idx = func_signature.DefineInput(air::InputInstanceID{});
  uint32_t base_instance_idx =
    func_signature.DefineInput(air::InputBaseInstance{});

  // the clip distances' output, or their first varying's: the outputs a stage defines are in order
  uint32_t clip_distance_out_idx = ~0u;
  bool clip_varyings = gs_passthrough && gs_passthrough->ClipDistanceVaryings;
  if (clip_varyings)
    for (uint32_t i = 0; i < pShaderInternal->clip_distance_scalars.size(); i++) {
      auto index = func_signature.DefineOutput(air::OutputVertex{.user = clip_varying_name(i), .type = air::msl_float});
      clip_distance_out_idx = std::min(clip_distance_out_idx, index);
    }
  else if (pShaderInternal->clip_distance_scalars.size()) {
    clip_distance_out_idx = func_signature.DefineOutput(
      air::OutputClipDistance{pShaderInternal->clip_distance_scalars.size()}
    );
  };
  // and whether each vertex is in front of each cull distance, for the pixel shader to cull by (SM50_CULL_VARYING)
  std::vector<uint32_t> cull_out_idx;
  if (gs_passthrough && gs_passthrough->CullDistanceVaryings)
    for (uint32_t i = 0; i < pShaderInternal->cull_distance_scalars.size(); i++)
      cull_out_idx.push_back(func_signature.DefineOutput(air::OutputVertex{.user = cull_varying_name(i), .type = air::msl_float}));

  auto binding_map = setup_binding(shader_info, func_signature, module, D3D10_SB_VERTEX_SHADER, rootsig);
  if (!binding_map)
    return llvm::make_error<UnsupportedFeature>("invalid root signature or missing resource binding");

  uint32_t rta_idx_out = ~0u;
  if (gs_passthrough && gs_passthrough->Data.RenderTargetArrayIndexReg != 255) {
    rta_idx_out =
      func_signature.DefineOutput(air::OutputRenderTargetArrayIndex{});
  }
  uint32_t va_idx_out = ~0u;
  if (gs_passthrough && gs_passthrough->Data.ViewportArrayIndexReg != 255) {
    va_idx_out = func_signature.DefineOutput(air::OutputViewportArrayIndex{});
  }

  // a view instanced draw's location, where the shader outputs no index of its own (SM50_SHADER_FLAG_VIEW_INSTANCING)
  uint32_t view_idx = DefineViewInstance(func_signature, pArgs), view_layer_out = ~0u, view_viewport_out = ~0u;
  if (view_idx != ~0u && !rasterization_disabled) {
    auto outputs = [&](microsoft::D3D10_SB_NAME name) {
      return std::ranges::any_of(pShaderInternal->output_signature, [&](auto &out) { return out.systemValue() == name; });
    };
    if (rta_idx_out == ~0u && !outputs(microsoft::D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX))
      view_layer_out = func_signature.DefineOutput(air::OutputRenderTargetArrayIndex{});
    if (va_idx_out == ~0u && !outputs(microsoft::D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX))
      view_viewport_out = func_signature.DefineOutput(air::OutputViewportArrayIndex{});
  }
  auto raster_scale = DefineRasterScale(func_signature);
  auto [function, function_metadata] = func_signature.CreateFunction(
    name, context, module, 0,
    rasterization_disabled
  );

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(options.flags, builder, nulldbg);
  air.RasterScale = function->getArg(raster_scale);
  LoadViewInstance(air, function, view_idx, !rasterization_disabled);

  setup_metal_version(module, options.flags);

  resource_map.vertex_id_with_base = function->getArg(vertex_idx);
  if (draw) {
    draw->load(builder, function);
    resource_map.base_vertex_id = draw->argument(3);
    // a contiguous range uses Metal's indexed draw. across a view boundary, fetch every index of the same primitive.
    auto fetch = llvm::BasicBlock::Create(context, "index", function);
    auto join = llvm::BasicBlock::Create(context, "vertex", function);
    auto native = builder.GetInsertBlock();
    builder.CreateCondBr(draw->indexed, fetch, join);
    builder.SetInsertPoint(fetch);
    auto vertex = builder.CreateAdd(draw->index(function->getArg(vertex_idx)), resource_map.base_vertex_id);
    builder.CreateBr(join);
    builder.SetInsertPoint(join);
    auto id = builder.CreatePHI(types._int, 2);
    id->addIncoming(function->getArg(vertex_idx), native);
    id->addIncoming(vertex, fetch);
    resource_map.vertex_id_with_base = id;
  } else {
    resource_map.base_vertex_id = function->getArg(base_vertex_idx);
    if (bound_base)
      resource_map.base_vertex_id = builder.CreateLoad(types._int, resource_map.base_vertex_id);
  }
  resource_map.instance_id_with_base = function->getArg(instance_idx);
  resource_map.base_instance_id = function->getArg(base_instance_idx);
  resource_map.vertex_id = builder.CreateSub(
    resource_map.vertex_id_with_base, resource_map.base_vertex_id
  );
  resource_map.instance_id = builder.CreateSub(
    resource_map.instance_id_with_base, resource_map.base_instance_id
  );

  resource_map.input = alloca_registers(builder, types._int4, types._float4, max_input_register);
  resource_map.input_element_count = max_input_register;
  resource_map.output = alloca_registers(builder, types._int4, types._float4, max_output_register, true);
  resource_map.output_element_count = max_output_register;

  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, air);

  auto ctx = make_context(builder, air, *binding_map, function, resource_map, types, *pShaderInternal, options);

  for (auto &effect : prologue)
    effect(ctx);
  if (auto err = convert_body(pShaderInternal->entry(), ctx, epilogue_bb))
    return err;
  auto value = run_epilogue(ctx, epilogue);

  if (pShaderInternal->clip_distance_scalars.size()) {
    auto clip_distance_ty = llvm::ArrayType::get(
      types._float, pShaderInternal->clip_distance_scalars.size()
    );
    pvalue clip_distance_array = llvm::ConstantAggregateZero::get(clip_distance_ty);
    unsigned clip_distance_idx = 0;
    for (auto &scalar : pShaderInternal->clip_distance_scalars) {
      auto distance = resource_map.output.load(builder, scalar.reg, scalar.component);
      if (clip_varyings)
        value = builder.CreateInsertValue(value, distance, {clip_distance_out_idx + clip_distance_idx++});
      else
        clip_distance_array = builder.CreateInsertValue(clip_distance_array, distance, {clip_distance_idx++});
    }
    if (!clip_varyings)
      value = builder.CreateInsertValue(
        value, clip_distance_array, {clip_distance_out_idx}
      );
  };
  for (uint32_t i = 0; value && i < cull_out_idx.size(); i++) {
    auto &scalar = pShaderInternal->cull_distance_scalars[i];
    auto distance = resource_map.output.load(builder, scalar.reg, scalar.component);
    auto in_front = builder.CreateFCmpOGE(distance, llvm::ConstantFP::get(types._float, 0.0));
    value = builder.CreateInsertValue(
        value,
        builder.CreateSelect(in_front, llvm::ConstantFP::get(types._float, 1.0), llvm::ConstantFP::get(types._float, 0.0)),
        {cull_out_idx[i]}
    );
  }

  if (value == nullptr) {
    builder.CreateRetVoid();
  } else {
    if (rta_idx_out != ~0u) {
      auto src_ptr = builder.CreateGEP(
        resource_map.output.type_int4,
        resource_map.output.ptr_int4,
        {builder.getInt32(0),
         builder.getInt32(gs_passthrough->Data.RenderTargetArrayIndexReg),
         builder.getInt32(gs_passthrough->Data.RenderTargetArrayIndexComponent)}
      );
      value = builder.CreateInsertValue(
        value, builder.CreateLoad(types._int, src_ptr), {rta_idx_out}
      );
    }
    if (va_idx_out != ~0u) {
      auto src_ptr = builder.CreateGEP(
        resource_map.output.type_int4,
        resource_map.output.ptr_int4,
        {builder.getInt32(0),
         builder.getInt32(gs_passthrough->Data.ViewportArrayIndexReg),
         builder.getInt32(gs_passthrough->Data.ViewportArrayIndexComponent)}
      );
      value = builder.CreateInsertValue(
        value, builder.CreateLoad(types._int, src_ptr), {va_idx_out}
      );
    }
    if (view_layer_out != ~0u)
      value = builder.CreateInsertValue(value, air.ViewLayer, {view_layer_out});
    if (view_viewport_out != ~0u)
      value = builder.CreateInsertValue(value, air.ViewViewport, {view_viewport_out});
    builder.CreateRet(value);
  }

  module.getOrInsertNamedMetadata("air.vertex")->addOperand(function_metadata);
  return llvm::Error::success();
};

llvm::Error convertDXBC(
  sm50_shader_t pShader, const char *name, llvm::LLVMContext &context,
  llvm::Module &module, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs, bool loops_may_wait
) {
  using namespace microsoft;

  auto pShaderInternal = (SM50ShaderInternal *)pShader;

  switch (pShaderInternal->shader_type) {
  case microsoft::D3D10_SB_PIXEL_SHADER:
    return convert_dxbc_pixel_shader(
      pShaderInternal, name, context, module, pArgs, loops_may_wait
    );
  case microsoft::D3D10_SB_VERTEX_SHADER:
    return convert_dxbc_vertex_shader(
      pShaderInternal, name, context, module, pArgs
    );
  case microsoft::D3D11_SB_COMPUTE_SHADER:
    return convert_dxbc_compute_shader(
      pShaderInternal, name, context, module, pArgs
    );
  case microsoft::D3D11_SB_HULL_SHADER:
  case microsoft::D3D11_SB_DOMAIN_SHADER:
    return llvm::make_error<UnsupportedFeature>(
      "Hull and domain shader cannot be independently converted."
    );
  case microsoft::D3D10_SB_GEOMETRY_SHADER:
    return llvm::make_error<UnsupportedFeature>(
      "Geometry shader cannot be independently converted."
    );
  case microsoft::D3D12_SB_MESH_SHADER:
  case microsoft::D3D12_SB_AMPLIFICATION_SHADER:
    return convert_dxil_mesh_stage(pShaderInternal, name, context, module, pArgs);
  case microsoft::D3D11_SB_RESERVED0:
    break;
  }
  if (pShaderInternal->shader_type == kShaderLibrary)
    return convert_dxil_ray_shader(pShaderInternal, name, context, module, pArgs);
  return llvm::make_error<UnsupportedFeature>("Not supported shader type");
};
} // namespace mullion::dxbc

bool CheckGSBBIsPassThrough(mullion::dxbc::BasicBlock *bb) {
  using namespace mullion::dxbc;
  if (bb->instructions.any(patterns{
        [](InstNop &) { return false; }, [](InstMov &mov) { return false; },
        [](InstEmit &) { return false; }, [](InstCut &) { return false; },
        [](auto &) { return true; }
      }))
    return false;

  return std::visit(
    patterns{
      [](mullion::dxbc::BasicBlockReturn) { return true; },
      [](mullion::dxbc::BasicBlockUnconditionalBranch uncond) {
        return CheckGSBBIsPassThrough(uncond.target);
      },
      [](auto) { return false; }
    },
    bb->target
  );
}

bool CheckGSSignatureIsPassThrough(
  microsoft::CSignatureParser &input, microsoft::CSignatureParser5 &output,
  MTL_GEOMETRY_SHADER_PASS_THROUGH &data
) {
  using namespace microsoft;

  data.RenderTargetArrayIndexComponent = 255;
  data.RenderTargetArrayIndexReg = 255;
  data.ViewportArrayIndexComponent = 255;
  data.ViewportArrayIndexReg = 255;

  if (output.NumStreams() > 1) {
    return false;
  }
  if (output.RasterizedStream()) {
    return false;
  }

  const D3D11_SIGNATURE_PARAMETER *input_parameters, *output_parameters;
  input.GetParameters(&input_parameters);
  output.Signature(0)->GetParameters(&output_parameters);
  size_t num_input, num_output;
  num_input = input.GetNumParameters();
  num_output = output.Signature(0)->GetNumParameters();
  if (num_output > num_input) {
    // at least it is a non-trivial shader that generates new data
    return false;
  }
  bool has_match_record;
  for (unsigned i = 0; i < num_output; i++) {
    has_match_record = false;
    const D3D11_SIGNATURE_PARAMETER &out = output_parameters[i];
    for (unsigned j = 0; j < num_input; j++) {
      const D3D11_SIGNATURE_PARAMETER &in = input_parameters[j];
      if (out.Register == in.Register && (out.Mask & in.Mask) == out.Mask) {
        if (out.SystemValue == D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX) {
          data.RenderTargetArrayIndexReg = out.Register;
          data.RenderTargetArrayIndexComponent = __builtin_ctz(out.Mask);
        } else if (out.SystemValue == D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX) {
          data.ViewportArrayIndexReg = out.Register;
          data.ViewportArrayIndexComponent = __builtin_ctz(out.Mask);
        } else {
          if (out.SemanticIndex != in.SemanticIndex) {
            return false;
          }
          if (strcasecmp(out.SemanticName, in.SemanticName)) {
            return false;
          }
        }
        has_match_record = true;
        break;
      }
    }
    if (!has_match_record) {
      return false;
    }
  }

  return true;
};

// a texture argument's stand-in for an unbound texture (MTL_SM50_SHADER_ARGUMENT_TEXTURE_TYPE_SHIFT): the Metal texture
// type of `kind`, as the binding declares it (lowering_texture_1d_to_2d), and the type the shader reads and writes it as
static uint32_t
stand_in_flags(llvm::air::Texture::ResourceKind kind, mullion::shader::common::ScalerDataType scaler) {
  using mullion::shader::common::ScalerDataType;
  auto &info = llvm::air::AIRBuilder::getTextureInfo(kind);
  WMTTextureType type = kind == llvm::air::Texture::texture_buffer ? WMTTextureTypeTextureBuffer
                       : info.is_ms   ? (info.is_array ? WMTTextureType2DMultisampleArray : WMTTextureType2DMultisample)
                       : info.is_cube ? (info.is_array ? WMTTextureTypeCubeArray : WMTTextureTypeCube)
                       : info.coord_dimension == 3 ? WMTTextureType3D
                       : info.coord_dimension == 2 ? (info.is_array ? WMTTextureType2DArray : WMTTextureType2D)
                                                   : (info.is_array ? WMTTextureType1DArray : WMTTextureType1D);
  uint32_t sample = scaler == ScalerDataType::Uint  ? SM50_SAMPLE_UINT
                    : scaler == ScalerDataType::Int ? SM50_SAMPLE_INT
                                                    : SM50_SAMPLE_FLOAT;
  return type << MTL_SM50_SHADER_ARGUMENT_TEXTURE_TYPE_SHIFT | sample << MTL_SM50_SHADER_ARGUMENT_SAMPLE_TYPE_SHIFT;
}

static int SM50InitializeUncached(
  const void *pBytecode, size_t BytecodeSize, sm50_shader_t *ppShader,
  MTL_SHADER_REFLECTION *pRefl, sm50_error_t *ppError
) {
  using namespace microsoft;
  using namespace mullion::dxbc;
  using namespace mullion::air;
  using namespace mullion::shader::common;
  if (ppError) {
    *ppError = nullptr;
  }
  // handed to the caller with a failure, and freed here otherwise
  auto errorObj = std::make_unique<SM50ErrorInternal>();
  llvm::raw_svector_ostream errorOut(errorObj->buf);
  auto fail = [&] {
    if (ppError)
      *ppError = (sm50_error_t)errorObj.release();
    return 1;
  };

  if (ppShader == nullptr) {
    errorOut << "ppShader can not be null\0";
    return fail();
  }

  ResetRefused();
  CDXBCParser DXBCParser;
  if (DXBCParser.ReadDXBC(pBytecode, BytecodeSize) != S_OK) {
    errorOut << "Invalid DXBC bytecode\0";
    return fail();
  }

  UINT codeBlobIdx = DXBCParser.FindNextMatchingBlob(DXBC_GenericShaderEx);
  if (codeBlobIdx == DXBC_BLOB_NOT_FOUND) {
    codeBlobIdx = DXBCParser.FindNextMatchingBlob(DXBC_GenericShader);
  }
  UINT dxilBlobIdx = DXBCParser.FindNextMatchingBlob(DXBC_DXIL);
  if (codeBlobIdx == DXBC_BLOB_NOT_FOUND && dxilBlobIdx == DXBC_BLOB_NOT_FOUND) {
    errorOut << "Invalid DXBC bytecode: shader blob not found\0";
    return fail();
  }

  // a DXIL part is read only within its size
  if (dxilBlobIdx != DXBC_BLOB_NOT_FOUND &&
      !dxil_program_valid(DXBCParser.GetBlob(dxilBlobIdx), DXBCParser.GetBlobSize(dxilBlobIdx))) {
    errorOut << "Invalid DXIL program header\0";
    return fail();
  }
  // DxilProgramHeader's version word has the shader's kind: a library has no signatures, only functions
  bool library = dxilBlobIdx != DXBC_BLOB_NOT_FOUND &&
                 *(const uint32_t *)DXBCParser.GetBlob(dxilBlobIdx) >> 16 == kShaderLibrary;
  CSignatureParser inputParser;
  if (!library && DXBCGetInputSignature(pBytecode, &inputParser) != S_OK) {
    errorOut << "Invalid DXBC bytecode: input signature not found\0";
    return fail();
  }
  CSignatureParser5 outputParser;
  if (!library && DXBCGetOutputSignature(pBytecode, &outputParser) != S_OK) {
    errorOut << "Invalid DXBC bytecode: output signature not found\0";
    return fail();
  }

  auto sm50_shader = new SM50ShaderInternal();
  auto shader_info = &(sm50_shader->shader_info);

  bool position_output = false;
  for (UINT stream = 0; stream < outputParser.NumStreams(); ++stream) {
    auto signature = outputParser.Signature(stream);
    const D3D11_SIGNATURE_PARAMETER *parameters;
    auto count = signature->GetParameters(&parameters);
    for (UINT i = 0; i < count; ++i) {
      position_output |= parameters[i].SystemValue == D3D10_SB_NAME_POSITION;
      if (signature == outputParser.RastSignature())
        sm50_shader->output_signature.emplace_back(parameters[i]);
    }
  }

  if (dxilBlobIdx != DXBC_BLOB_NOT_FOUND) {
    // hull and domain shaders carry one; it names each tessellation factor register
    CSignatureParser patchParser;
    DXBCGetPatchConstantSignature(pBytecode, &patchParser);
    if (auto err = read_dxil(DXBCParser.GetBlob(dxilBlobIdx), sm50_shader, inputParser, outputParser, patchParser)) {
      errorOut << llvm::toString(std::move(err));
      delete sm50_shader;
      return fail();
    }
  } else {
    // 1. Collect information about the shader.
    D3D10ShaderBinary::CShaderCodeParser CodeParser((CShaderToken *)DXBCParser.GetBlob(codeBlobIdx));
    sm50_shader->shader_type = CodeParser.ShaderType();
    sm50_shader->bbs = read_control_flow(CodeParser, sm50_shader, inputParser, outputParser);
  }
  // tokens or a signature the converter could not take refuse the shader, now that reading is over (Refuse)
  if (auto reason = Refused()) {
    // what the converter does not support yet is said as such ("unsupported: ...")
    if (std::string_view(reason).starts_with("unsupported:"))
      errorOut << reason;
    else
      errorOut << "Invalid DXBC bytecode: " << reason;
    delete sm50_shader;
    return fail();
  }

  // a library's shaders bind their resources through root signatures only
  if (library) {
    *ppShader = sm50_shader;
    return 0;
  }

  auto &binding_table = shader_info->binding_table;
  auto &binding_table_cbuffer = shader_info->binding_table_cbuffer;

  uint16_t binding_cbuffer_mask = 0;
  uint16_t binding_sampler_mask = 0;
  uint64_t binding_uav_mask = 0;
  uint64_t binding_srv_hi_mask = 0;
  uint64_t binding_srv_lo_mask = 0;

  for (auto &[range_id, cbv] : shader_info->cbufferMap) {
    if (cbv.first_row == SM50_CONSTANT_BUFFER_ROWS)
      cbv.first_row = 0;
    // TODO: abstract SM 5.0 binding
    cbv.arg_index = binding_table_cbuffer.DefineBuffer(
      "cb" + std::to_string(range_id), AddressSpace::constant,
      MemoryAccess::read, msl_uint4,
      GetArgumentIndex(SM50BindingType::ConstantBuffer, range_id)
    );
    cbv.arg_metadata_index = binding_table_cbuffer.DefineInteger64(
      "meta_cb" + std::to_string(range_id),
      GetArgumentIndex(SM50BindingType::ConstantBuffer, range_id) + 1
    );
    sm50_shader->args_reflection_cbuffer.push_back({
        .Type = SM50BindingType::ConstantBuffer,
        .SM50BindingSlot = range_id,
        .Flags = MTL_SM50_SHADER_ARGUMENT_BUFFER | MTL_SM50_SHADER_ARGUMENT_READ_ACCESS |
                 static_cast<MTL_SM50_SHADER_ARGUMENT_FLAG>(cbv.first_row << MTL_SM50_SHADER_ARGUMENT_FIRST_ROW_SHIFT),
        .StructurePtrOffset = cbv.arg_index,
    });
    binding_cbuffer_mask |= (1 << range_id);
  }
  for (auto &[range_id, sampler] : shader_info->samplerMap) {
    // TODO: abstract SM 5.0 binding
    auto attr_index = GetArgumentIndex(SM50BindingType::Sampler, range_id);
    sampler.arg_index =
      binding_table.DefineSampler("s" + std::to_string(range_id), attr_index);
    sampler.arg_cube_index =
      binding_table.DefineSampler("cube_s" + std::to_string(range_id), attr_index + 1);
    sampler.arg_metadata_index = binding_table.DefineInteger64(
      "meta_s" + std::to_string(range_id), attr_index + 2
    );
    sm50_shader->args_reflection.push_back({
      .Type = SM50BindingType::Sampler,
      .SM50BindingSlot = range_id,
      .Flags = (MTL_SM50_SHADER_ARGUMENT_FLAG)0,
      .StructurePtrOffset = sampler.arg_index,
    });
    binding_sampler_mask |= (1 << range_id);
  }
  for (auto &[range_id, srv] : shader_info->srvMap) {
    auto attr_index = GetArgumentIndex(SM50BindingType::SRV, range_id);
    if (srv.resource_type != ResourceType::NonApplicable) {
      // TODO: abstract SM 5.0 binding
      auto access = srv.sampled ? MemoryAccess::sample : MemoryAccess::read;
      auto texture_kind = to_air_resource_type(srv.resource_type, srv.compared);
      auto scaler_type = to_air_scaler_type(srv.scaler_type);
      srv.arg_index = binding_table.DefineTexture(
        "t" + std::to_string(range_id), texture_kind, access, scaler_type,
        attr_index, std::nullopt, srv.compared
      );
    } else {
      srv.arg_index = binding_table.DefineBuffer(
        "t" + std::to_string(range_id),
        AddressSpace::device, // it needs to be `device` since `constant` has
                              // size and alignment restriction
        MemoryAccess::read, msl_uint, attr_index
      );
    }
    srv.arg_metadata_index = binding_table.DefineInteger64(
      "meta_t" + std::to_string(range_id), attr_index + 1
    );
    MTL_SM50_SHADER_ARGUMENT_FLAG flags = (MTL_SM50_SHADER_ARGUMENT_FLAG)0;
    if (srv.resource_type == ResourceType::NonApplicable) {
      flags |= MTL_SM50_SHADER_ARGUMENT_ELEMENT_WIDTH |
               MTL_SM50_SHADER_ARGUMENT_BUFFER;
    } else if (srv.resource_type == ResourceType::TextureBuffer) {
      flags |= MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET |
               MTL_SM50_SHADER_ARGUMENT_TEXTURE;
    } else {
      flags |= MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP |
               MTL_SM50_SHADER_ARGUMENT_TEXTURE;
      if (llvm::air::AIRBuilder::getTextureInfo(to_air_resource_type(srv.resource_type, srv.compared)).is_ms)
        flags |= MTL_SM50_SHADER_ARGUMENT_TEXTURE_MULTISAMPLE;
      switch (srv.resource_type) {
      case ResourceType::Texture1DArray:
      case ResourceType::Texture2DArray:
      case ResourceType::Texture2DMultisampledArray:
      case ResourceType::TextureCubeArray:
        flags |= MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY;
        break;
      default:
        break;
      }
    }
    if (srv.read || srv.sampled || srv.compared) {
      flags |= MTL_SM50_SHADER_ARGUMENT_READ_ACCESS;
    }
    if (srv.resource_type != ResourceType::NonApplicable)
      flags |= (MTL_SM50_SHADER_ARGUMENT_FLAG)stand_in_flags(
        lowering_texture_1d_to_2d(to_air_resource_type(srv.resource_type, srv.compared), srv.compared), srv.scaler_type
      );
    sm50_shader->args_reflection.push_back({
      .Type = SM50BindingType::SRV,
      .SM50BindingSlot = range_id,
      .Flags = flags,
      .StructurePtrOffset = srv.arg_index,
    });
    if (range_id & 64) {
      binding_srv_hi_mask |= (1ULL << (range_id - 64));
    } else {
      binding_srv_lo_mask |= (1ULL << range_id);
    }
  }
  for (auto &[range_id, uav] : shader_info->uavMap) {
    auto access =
      uav.written ? (uav.fenced() ? MemoryAccess::read_write : MemoryAccess::write)
                  : MemoryAccess::read;
    auto attr_index = GetArgumentIndex(SM50BindingType::UAV, range_id);
    if (uav.resource_type != ResourceType::NonApplicable) {
      auto texture_kind = to_air_resource_type(uav.resource_type);
      auto scaler_type = to_air_scaler_type(uav.scaler_type);
      uav.arg_index = binding_table.DefineTexture(
        "u" + std::to_string(range_id), texture_kind, access, scaler_type,
        attr_index, uav.rasterizer_order ? std::optional(1) : std::nullopt
      );
    } else {
      uav.arg_index = binding_table.DefineBuffer(
        "u" + std::to_string(range_id), AddressSpace::device, access, msl_uint,
        attr_index, uav.rasterizer_order ? std::optional(1) : std::nullopt
      );
    }
    uav.arg_metadata_index = binding_table.DefineInteger64(
      "meta_u" + std::to_string(range_id), attr_index + 1
    );
    if (uav.with_counter) {
      uav.arg_counter_index = binding_table.DefineBuffer(
        "counter" + std::to_string(range_id), AddressSpace::device,
        MemoryAccess::read_write, msl_uint, attr_index + 2,
        uav.rasterizer_order ? std::optional(1) : std::nullopt
      );
    }
    MTL_SM50_SHADER_ARGUMENT_FLAG flags = (MTL_SM50_SHADER_ARGUMENT_FLAG)0;
    if (uav.resource_type == ResourceType::NonApplicable) {
      flags |= MTL_SM50_SHADER_ARGUMENT_ELEMENT_WIDTH |
               MTL_SM50_SHADER_ARGUMENT_BUFFER;
    } else if (uav.resource_type == ResourceType::TextureBuffer) {
      flags |= MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET |
               MTL_SM50_SHADER_ARGUMENT_TEXTURE;
    } else {
      flags |= MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP |
               MTL_SM50_SHADER_ARGUMENT_TEXTURE;
      switch (uav.resource_type) {
      case ResourceType::Texture1DArray:
      case ResourceType::Texture2DArray:
      case ResourceType::Texture2DMultisampledArray:
      case ResourceType::TextureCubeArray:
        flags |= MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY;
        break;
      default:
        break;
      }
    }
    if (uav.read) {
      flags |= MTL_SM50_SHADER_ARGUMENT_READ_ACCESS;
    }
    if (uav.written) {
      flags |= MTL_SM50_SHADER_ARGUMENT_WRITE_ACCESS;
    }
    if (uav.loaded && !uav.rasterizer_order) {
      flags |= MTL_SM50_SHADER_ARGUMENT_LOAD_ACCESS;
    }
    if (uav.with_counter) {
      flags |= MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER;
    }
    if (uav.resource_type != ResourceType::NonApplicable)
      flags |= (MTL_SM50_SHADER_ARGUMENT_FLAG)stand_in_flags(lowering_texture_1d_to_2d(to_air_resource_type(uav.resource_type)), uav.scaler_type);
    sm50_shader->args_reflection.push_back({
      .Type = SM50BindingType::UAV,
      .SM50BindingSlot = range_id,
      .Flags = flags,
      .StructurePtrOffset = uav.arg_index,
    });
    // a DXIL range id can pass 63; any UAV keeps the mask nonzero
    binding_uav_mask |= range_id < 64 ? (1ULL << range_id) : (1ULL << 63);
  }

  if (sm50_shader->shader_type == microsoft::D3D11_SB_HULL_SHADER &&
      !sm50_shader->shader_info.no_control_point_phase_passthrough) {
    assert(sm50_shader->max_output_register == 0);
    uint32_t num_input_params = inputParser.GetNumParameters();
    D3D11_SIGNATURE_PARAMETER const * params;
    inputParser.GetParameters(&params);
    for (unsigned i = 0; i < num_input_params; i++) {
      sm50_shader->max_output_register = std::max(
        sm50_shader->max_output_register,
        params[i].Register + 1
      );
    }
  }

  if (pRefl) {
    pRefl->ConstanttBufferTableBindIndex =
      sm50_shader->args_reflection_cbuffer.size() > 0 ? 29 : ~0u;
    pRefl->ArgumentBufferBindIndex =
      sm50_shader->args_reflection.size() > 0 ? 30 : ~0u;
    pRefl->ConstantBufferSlotMask = binding_cbuffer_mask;
    pRefl->SamplerSlotMask = binding_sampler_mask;
    pRefl->PositionOutput = position_output;
    pRefl->SRVSlotMaskHi = binding_srv_hi_mask;
    pRefl->SRVSlotMaskLo = binding_srv_lo_mask;
    pRefl->UAVSlotMask = binding_uav_mask;
    pRefl->NumConstantBuffers = sm50_shader->args_reflection_cbuffer.size();
    pRefl->NumArguments = sm50_shader->args_reflection.size();
    if (sm50_shader->shader_type == microsoft::D3D10_SB_VERTEX_SHADER) {
      pRefl->VertexShader.VertexID = sm50_shader->vertex_id;
      pRefl->VertexShader.FixedViewport = std::ranges::none_of(sm50_shader->func_signature.Outputs(), [](auto &output) {
        return std::holds_alternative<mullion::air::OutputViewportArrayIndex>(output);
      });
    }
    // a compute shader's threadgroup size, as a mesh or amplification shader's
    if (sm50_shader->shader_type == microsoft::D3D11_SB_COMPUTE_SHADER ||
        sm50_shader->shader_type == microsoft::D3D12_SB_MESH_SHADER ||
        sm50_shader->shader_type == microsoft::D3D12_SB_AMPLIFICATION_SHADER) {
      pRefl->ThreadgroupSize[0] = sm50_shader->threadgroup_size[0];
      pRefl->ThreadgroupSize[1] = sm50_shader->threadgroup_size[1];
      pRefl->ThreadgroupSize[2] = sm50_shader->threadgroup_size[2];
    }
    pRefl->GroupsWorkTogether = sm50_shader->groups_work_together;
    pRefl->GroupsStateAcrossBarrier = sm50_shader->groups_meet_in_loop;
    pRefl->DeviceAtomics64 = sm50_shader->device_atomics64;
    pRefl->DeviceAtomics64Native = sm50_shader->device_atomics64_native;
    pRefl->UsesRayQuery = sm50_shader->uses_ray_query;
    // a mesh shader's conservative triangles: its outputs wait in threadgroup memory, 16 KB of it, for a mesh of its
    // triangles, three vertices each of its components and the conservative rasterizer's, each primitive its own
    // and four words. a group too large for one mesh runs once for each, which one that writes resources cannot
    pRefl->MeshMaxPrimitives = sm50_shader->mesh_max_primitives;
    pRefl->MeshPayloadSize = sm50_shader->payload_size;
    pRefl->MeshConservativeTriangles = 0;
    if (sm50_shader->shader_type == microsoft::D3D12_SB_MESH_SHADER && !sm50_shader->mesh_lines) {
      uint32_t components[2] = {};
      for (uint32_t primitive = 0; primitive < 2; primitive++)
        for (auto &e : sm50_shader->mesh_outputs[primitive])
          components[primitive] += e.rows * e.cols;
      uint32_t staged = sm50_shader->mesh_max_vertices * (components[0] + 1) * 4 +
                        sm50_shader->mesh_max_primitives * (components[1] * 4 + 8);
      uint32_t vertex_size = (components[0] + mullion::dxbc::conservative_floats) * 4;
      uint32_t triangles = staged <= mullion::dxbc::conservative_stash_limit
                               ? std::min({256u / 3, 512u, std::max(sm50_shader->mesh_max_primitives, 1u)})
                               : 0;
      while (triangles && mullion::dxbc::mesh_size(3 * triangles, vertex_size, triangles * (4 + components[1])) >
                              mullion::dxbc::mesh_size_limit)
        triangles--;
      if (triangles < std::max(sm50_shader->mesh_max_primitives, 1u) &&
          llvm::any_of(shader_info->uavMap, [](const auto &uav) { return uav.second.written; }))
        triangles = 0;
      pRefl->MeshConservativeTriangles = triangles;
    }
    if (sm50_shader->shader_type == microsoft::D3D11_SB_HULL_SHADER) {
      auto threads_per_patch = next_pow2(sm50_shader->hull_maximum_threads_per_patch);
      if (threads_per_patch > 32) {
        errorOut << "Threadgroup size of tessellation pipeline is too large.";
        return fail();
      }
      auto patch_per_group = 32 / threads_per_patch;
      float max_tesselation_factor = sm50_shader->max_tesselation_factor;

      // with room for stream output, which a pipeline may add to the hull shader later
      while (estimate_payload_size(sm50_shader, max_tesselation_factor, patch_per_group) + stream_output_payload_size > 16384) {
        if (patch_per_group == 1) {
          if (max_tesselation_factor > 1.0f) {
            max_tesselation_factor = std::max(max_tesselation_factor - 2.0f, 1.0f);
          } else {
            errorOut << "Payload size of tessellation pipeline is too large.";
            return fail();
          }
        } else {
          patch_per_group = patch_per_group >> 1;
        }
      }
      sm50_shader->hull_maximum_threads_per_patch = 32 / patch_per_group;
      sm50_shader->max_tesselation_factor = max_tesselation_factor;

      pRefl->ThreadsPerPatch = sm50_shader->hull_maximum_threads_per_patch;
      // an upper bound of the payload a draw's object threadgroup declares, for the draw's memory budget
      pRefl->MeshPayloadSize = uint32_t(estimate_payload_size(sm50_shader, max_tesselation_factor, patch_per_group));
      pRefl->Tessellator = {
        .Partition = sm50_shader->tessellation_partition,
        .MaxFactor = sm50_shader->max_tesselation_factor,
        .OutputPrimitive = (MTL_TESSELLATOR_OUTPUT_PRIMITIVE
        )sm50_shader->tessellator_output_primitive,
        .Domain = sm50_shader->tessellation_domain,
      };
    }
    if (sm50_shader->shader_type == microsoft::D3D11_SB_DOMAIN_SHADER) {
      // every output register is a float4 there, and each clip distance a float
      pRefl->PostTessellator = {
          .MeshVertexSize = uint32_t(
              sm50_shader->max_output_register * sizeof(float[4]) +
              sm50_shader->clip_distance_scalars.size() * sizeof(float)
          )
      };
    }
    if (sm50_shader->shader_type == microsoft::D3D10_SB_GEOMETRY_SHADER) {
      if (binding_cbuffer_mask || binding_sampler_mask || binding_uav_mask ||
          binding_srv_hi_mask || binding_srv_lo_mask ||
          !CheckGSBBIsPassThrough(sm50_shader->entry())) {
        pRefl->GeometryShader.GSPassThrough = ~0u;
      } else {
        CheckGSSignatureIsPassThrough(
          inputParser, outputParser, pRefl->GeometryShader.Data
        );
      }
      pRefl->GeometryShader.Primitive = sm50_shader->gs_input_primitive;
      pRefl->GeometryShader.InstanceCount = sm50_shader->gs_instance_count;
      // a grown triangle's vertex: the position, the varyings and the conservative rasterizer's, and clip distances;
      // the triangle carries what Metal's primitives may, counted as four words. Metal has 256 vertices and 512
      // primitives
      uint32_t triangles = sm50_shader->gs_max_vertex_output >= 3 ? sm50_shader->gs_max_vertex_output - 2 : 0;
      uint32_t vertex_size = sizeof(float[4]) +
                             (sm50_shader->num_mesh_vertex_data + mullion::dxbc::conservative_floats) * 4 +
                             sm50_shader->clip_distance_scalars.size() * sizeof(float);
      pRefl->GeometryShader.ConservativeFits =
          sm50_shader->gs_output_topology == microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP && triangles &&
          3 * triangles <= 256 && triangles <= 512 &&
          mullion::dxbc::mesh_size(3 * triangles, vertex_size, triangles * 4) <= mullion::dxbc::mesh_size_limit;
      pRefl->GeometryShader.OutputTopology = sm50_shader->gs_output_topology;
      bool strip_lines = sm50_shader->gs_output_topology == microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP;
      uint32_t emitted = sm50_shader->gs_max_vertex_output >= (strip_lines ? 2 : 3)
                             ? sm50_shader->gs_max_vertex_output - (strip_lines ? 1 : 2)
                             : 0;
      uint32_t quads = emitted * (strip_lines ? 1 : 3);
      pRefl->GeometryShader.DiamondFits =
          (strip_lines || sm50_shader->gs_output_topology == microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) &&
          quads && 4 * quads <= 256 && 2 * quads <= 512 &&
          mullion::dxbc::mesh_size(4 * quads, vertex_size, 2 * quads * 4) <= mullion::dxbc::mesh_size_limit;
      pRefl->GeometryShader.FixedEmits = mullion::dxbc::fixed_stream_primitives(sm50_shader).has_value();
      pRefl->GeometryShader.MeshInvocations = mullion::dxbc::geometry_mesh_invocations(sm50_shader);
    }
    if (sm50_shader->shader_type == microsoft::D3D10_SB_PIXEL_SHADER) {
      pRefl->PixelShader = {sm50_shader->pso_valid_output_reg_mask, sm50_shader->ps_has_coverage_output, 0, 0,
                            sm50_shader->ps_has_coverage_input, sm50_shader->ps_flat_input_mask,
                            sm50_shader->ps_noperspective_input_mask};
      // EvaluateAttribute* evaluates where the shader chooses, which coarse shading does not move
      pRefl->PixelShader.FineShading = sm50_shader->ps_fine_shading || sm50_shader->shader_info.pull_mode_reg_mask;
      pRefl->PixelShader.PrimitiveID = sm50_shader->ps_primitive_id;
      pRefl->PixelShader.Barycentrics = sm50_shader->shader_info.use_barycentrics;
      pRefl->PixelShader.DepthOutput = sm50_shader->ps_depth_output;
      pRefl->PixelShader.EarlyTests = sm50_shader->func_signature.EarlyFragmentTests();
      pRefl->PixelShader.Discards = sm50_shader->shader_info.discards;
      pRefl->PixelShader.VertexValues = sm50_shader->shader_info.vertex_value_reg_mask != 0;
      pRefl->PixelShader.InnerCoverage = sm50_shader->shader_info.use_inner_coverage;
      pRefl->PixelShader.PositionDepth = (sm50_shader->ps_position_mask & 4) != 0;
      for (auto &out : sm50_shader->output_signature) {
        if (out.reg() >= std::size(SM50_PIXEL_SHADER_STATE{}.pixel_formats))
          continue;
        pRefl->PixelShader.SintRenderTargets |=
            uint32_t(out.componentType() == RegisterComponentType::Int) << out.reg();
        pRefl->PixelShader.UintRenderTargets |=
            uint32_t(out.componentType() == RegisterComponentType::Uint) << out.reg();
      }
    }
    pRefl->ShadingRateOutput = 0;
    switch (sm50_shader->shader_type) {
    case microsoft::D3D10_SB_GEOMETRY_SHADER:
      pRefl->OutputPrimitive = sm50_shader->gs_output_topology == microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_POINTLIST  ? 1
                               : sm50_shader->gs_output_topology == microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP ? 2
                                                                                                                    : 3;
      break;
    case microsoft::D3D11_SB_HULL_SHADER:
      // the tessellator's two windings are both triangles
      pRefl->OutputPrimitive = std::min<uint32_t>(sm50_shader->tessellator_output_primitive, 3);
      break;
    case microsoft::D3D12_SB_MESH_SHADER:
      pRefl->OutputPrimitive = sm50_shader->mesh_lines ? 2 : 3;
      break;
    default:
      pRefl->OutputPrimitive = 0;
    }
    for (auto &out : sm50_shader->output_signature)
      if (out.systemValue() == D3D12_SB_NAME_SHADING_RATE &&
          (sm50_shader->shader_type == microsoft::D3D10_SB_VERTEX_SHADER ||
           sm50_shader->shader_type == microsoft::D3D10_SB_GEOMETRY_SHADER))
        pRefl->ShadingRateOutput = 1 + out.reg() * 4 + std::countr_zero(out.mask());
    pRefl->NumOutputElement = sm50_shader->max_output_register;
    pRefl->CullDistances = sm50_shader->cull_distance_scalars.size();
    pRefl->ClipDistances = sm50_shader->clip_distance_scalars.size();
    pRefl->ArgumentTableQwords = binding_table.Size();
  }

  *ppShader = sm50_shader;
  return 0;
};

AIRCONV_API void SM50GetArgumentsInfo(
  sm50_shader_t pShader, struct MTL_SM50_SHADER_ARGUMENT *pConstantBuffers,
  struct MTL_SM50_SHADER_ARGUMENT *pArguments
) {
  auto sm50_shader = (mullion::dxbc::SM50ShaderInternal *)pShader;
  if (pConstantBuffers && sm50_shader->args_reflection_cbuffer.size())
    memcpy(
      pConstantBuffers, sm50_shader->args_reflection_cbuffer.data(),
      sm50_shader->args_reflection_cbuffer.size() *
        sizeof(struct MTL_SM50_SHADER_ARGUMENT)
    );
  if (pArguments && sm50_shader->args_reflection.size())
    memcpy(
      pArguments, sm50_shader->args_reflection.data(),
      sm50_shader->args_reflection.size() *
        sizeof(struct MTL_SM50_SHADER_ARGUMENT)
    );
}

AIRCONV_API int SM50GetRayShader(
  sm50_shader_t pShader, uint32_t Index, char *pName, size_t NameSize, struct SM50_RAY_SHADER_INFO *pInfo
) {
  auto &shaders = ((mullion::dxbc::SM50ShaderInternal *)pShader)->ray_shaders;
  if (Index >= shaders.size())
    return 0;
  if (NameSize)
    pName[shaders[Index].name.copy(pName, NameSize - 1)] = 0;
  *pInfo = shaders[Index].info;
  return 1;
}

namespace {
// what the compile entry points share: the error handed back on failure, the context and module a conversion fills,
// and the module written as the caller's bitcode
struct Compilation {
  bool loops_may_wait = false;
  sm50_error_t *ppError;
  std::unique_ptr<SM50ErrorInternal> error = std::make_unique<SM50ErrorInternal>();
  llvm::raw_svector_ostream out{error->buf};
  llvm::LLVMContext context;
  mullion::air::typed::Scope typed_scope{context};
  std::unique_ptr<llvm::Module> module;

  explicit Compilation(sm50_error_t *ppError) : ppError(ppError) {
    if (ppError)
      *ppError = nullptr;
    module = std::make_unique<llvm::Module>("shader.air", context);
    mullion::initializeModule(*module);
  }

  int
  Fail(int code = 1) {
    if (ppError)
      *ppError = (sm50_error_t)error.release();
    return code;
  }

  int
  Fail(llvm::Error err) {
    out << llvm::toString(std::move(err));
    return Fail();
  }

  int
  Write(sm50_bitcode_t *ppBitcode) {
    auto compiled = std::make_unique<SM50CompiledBitcodeInternal>();
    llvm::raw_svector_ostream OS(compiled->vec);
    if (auto err = mullion::metallib::MetallibWriter().Write(*module, OS))
      return Fail(std::move(err));
    module.reset();
    *ppBitcode = (sm50_bitcode_t)compiled.release();
    return 0;
  }
};
} // namespace

AIRCONV_API int
SM50CompileRayDispatcher(
    enum SM50_RAY_DISPATCHER Dispatcher, const struct SM50_RAY_DISPATCHED_SHADER *pShaders, uint32_t ShaderCount,
    uint32_t Table, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  Compilation c(ppError);
  if (!ppBitcode || (ShaderCount && !pShaders)) {
    c.out << "the dispatcher has no shaders or no bitcode to give";
    return c.Fail();
  }
  if (auto err = mullion::dxbc::convert_ray_dispatcher(
          c.context, *c.module, Dispatcher, llvm::ArrayRef(pShaders, ShaderCount), Table
      ))
    return c.Fail(std::move(err));
  // Metal says of ill-formed IR only "Failed to materializeAll"
  if (llvm::verifyModule(*c.module, &c.out))
    return c.Fail();
  return c.Write(ppBitcode);
}

namespace {
// the DXIL parse already holds its module. keep one digest instead of a second copy of the input.
struct BytecodeKey {
  size_t size;
  llvm::XXH128_hash_t digest;
  bool operator==(const BytecodeKey &) const = default;
};
struct BytecodeKeyHash {
  size_t operator()(const BytecodeKey &key) const { return key.digest.low64; }
};
// what SM50Initialize made of each bytecode that pipelines still use: a pipeline made of shaders another pipeline
// already uses shares their parse (for DXIL, the whole module parsed again for its reflection) and its reflection.
// compilations only read a shader (a library's ray shaders aside, which are not shared), so they can share it
struct InitializedShader {
  BytecodeKey key;
  MTL_SHADER_REFLECTION reflection;
  unsigned references;
};
std::mutex initialized_mutex;
std::unordered_map<BytecodeKey, mullion::dxbc::SM50ShaderInternal *, BytecodeKeyHash> initialized_by_bytecode;
std::unordered_map<mullion::dxbc::SM50ShaderInternal *, std::unique_ptr<InitializedShader>> initialized;
} // namespace

AIRCONV_API int SM50Initialize(
  const void *pBytecode, size_t BytecodeSize, sm50_shader_t *ppShader,
  MTL_SHADER_REFLECTION *pRefl, sm50_error_t *ppError
) {
  if (!pBytecode || !BytecodeSize || !ppShader)
    return SM50InitializeUncached(pBytecode, BytecodeSize, ppShader, pRefl, ppError);
  BytecodeKey key{BytecodeSize, llvm::xxh3_128bits(static_cast<const uint8_t *>(pBytecode), BytecodeSize)};
  {
    std::lock_guard lock(initialized_mutex);
    if (auto found = initialized_by_bytecode.find(key); found != initialized_by_bytecode.end()) {
      auto &entry = *initialized.at(found->second);
      entry.references++;
      if (pRefl)
        *pRefl = entry.reflection;
      if (ppError)
        *ppError = nullptr;
      *ppShader = found->second;
      return 0;
    }
  }
  // Never hold a mutex across SM50InitializeUncached: Wine aborts a faulting unix call via
  // non-local jump without running C++ destructors, which would permanently leak any held lock.
  MTL_SHADER_REFLECTION reflection{};
  if (int ret = SM50InitializeUncached(pBytecode, BytecodeSize, ppShader, &reflection, ppError))
    return ret;
  auto shader = (mullion::dxbc::SM50ShaderInternal *)*ppShader;
  if (pRefl)
    *pRefl = reflection;
  if (shader->shader_type == mullion::dxbc::kShaderLibrary)
    return 0;
  std::unique_ptr<mullion::dxbc::SM50ShaderInternal> duplicate;
  {
    std::lock_guard lock(initialized_mutex);
    if (auto found = initialized_by_bytecode.find(key); found != initialized_by_bytecode.end()) {
      // Another thread initialized the same bytecode concurrently; destroy ours after unlocking.
      duplicate.reset(shader);
      auto &entry = *initialized.at(found->second);
      entry.references++;
      if (pRefl)
        *pRefl = entry.reflection;
      *ppShader = found->second;
      return 0;
    }
    initialized_by_bytecode.emplace(key, shader);
    auto entry = std::make_unique<InitializedShader>(InitializedShader{key, reflection, 1});
    initialized.emplace(shader, std::move(entry));
  }
  return 0;
}

AIRCONV_API void SM50Destroy(sm50_shader_t pShader) {
  auto shader = (mullion::dxbc::SM50ShaderInternal *)pShader;
  {
    std::lock_guard lock(initialized_mutex);
    if (auto found = initialized.find(shader); found != initialized.end()) {
      if (--found->second->references)
        return;
      initialized_by_bytecode.erase(found->second->key);
      initialized.erase(found);
    }
  }
  delete shader;
}

template <typename Convert>
static int
CompilePipelineStage(sm50_bitcode_t *ppBitcode, sm50_error_t *ppError, bool tessellation, Convert &&convert) {
  for (bool retry = false;; retry = true) {
    Compilation c(ppError);
    c.loops_may_wait = retry;
    if (!ppBitcode) {
      c.out << "ppBitcode can not be null";
      return c.Fail();
    }
    bool use_msad = false;
    if (auto err = convert(c, use_msad)) {
      int result = SM50_COMPILE_FAILED;
      llvm::handleAllErrors(std::move(err), [&](const llvm::ErrorInfoBase &error) {
        if (error.convertToErrorCode() == std::errc::no_such_file_or_directory)
          result = SM50_COMPILE_UNRESOLVED;
        error.log(c.out);
      });
      return c.Fail(result);
    }
    if (use_msad)
      mullion::linkMSAD(*c.module);
    mullion::linkSamplePos(*c.module);
    if (tessellation)
      mullion::linkTessellation(*c.module);
    if (!mullion::runOptimizationPasses(*c.module, c.out))
      return c.Fail();
    if (retry || !c.module->getNamedMetadata("air.fragment") ||
        llvm::none_of(*c.module, [](auto &f) { return f.hasFnAttribute(llvm::air::kIfLoopsEnd); }))
      return c.Write(ppBitcode);
  }
}

AIRCONV_API int SM50Compile(
  sm50_shader_t pShader, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return CompilePipelineStage(ppBitcode, ppError, false, [&](Compilation &c, bool &use_msad) {
    // the root constants a pixel shader is specialized on, read where its root signature's bindings are made
    struct SpecializedScope {
      SpecializedScope(const SM50_SHADER_ROOT_CONSTANTS_DATA *data) { mullion::dxbc::specialized_root_constants = data; }
      ~SpecializedScope() { mullion::dxbc::specialized_root_constants = nullptr; }
    } specialized_scope(mullion::dxbc::argument<SM50_SHADER_ROOT_CONSTANTS>(pArgs));
    use_msad = ((mullion::dxbc::SM50ShaderInternal *)pShader)->shader_info.use_msad;
    return mullion::dxbc::convertDXBC(pShader, FunctionName, c.context, *c.module, pArgs, c.loops_may_wait);
  });
}

AIRCONV_API int SM50CompileTessellationPipelineHull(
  sm50_shader_t pVertexShader, sm50_shader_t pHullShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pHullShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return CompilePipelineStage(ppBitcode, ppError, true, [&](Compilation &c, bool &use_msad) {
    auto *hs = (mullion::dxbc::SM50ShaderInternal *)pHullShader;
    use_msad = hs->shader_info.use_msad;
    return mullion::dxbc::convert_dxbc_vertex_hull_shader(
        (mullion::dxbc::SM50ShaderInternal *)pVertexShader, hs, FunctionName, c.context, *c.module, pHullShaderArgs
    );
  });
}

AIRCONV_API int SM50CompileTessellationPipelineDomain(
  sm50_shader_t pHullShader, sm50_shader_t pDomainShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pDomainShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return CompilePipelineStage(ppBitcode, ppError, true, [&](Compilation &c, bool &use_msad) {
    auto *hs = (mullion::dxbc::SM50ShaderInternal *)pHullShader;
    auto *ds = (mullion::dxbc::SM50ShaderInternal *)pDomainShader;
    // with a geometry shader after it the domain shader runs in the geometry shader's function
    auto pso_tess = mullion::dxbc::argument<SM50_SHADER_PSO_TESSELLATOR>(pDomainShaderArgs);
    auto *gs = pso_tess ? (mullion::dxbc::SM50ShaderInternal *)pso_tess->geometry : nullptr;
    // stream output with none runs through one that passes the tessellator's primitives on
    std::unique_ptr<mullion::dxbc::SM50ShaderInternal> pass_through;
    if (!gs && mullion::dxbc::argument<SM50_SHADER_STREAM_OUTPUT>(pDomainShaderArgs)) {
      pass_through = mullion::dxbc::pass_through_geometry(*ds, mullion::dxbc::get_primitive_vertices(hs->tessellator_output_primitive));
      gs = pass_through.get();
    }
    use_msad = ds->shader_info.use_msad || (gs && gs->shader_info.use_msad);
    return gs ? mullion::dxbc::convert_dxbc_geometry_shader(gs, FunctionName, ds, c.context, *c.module, pDomainShaderArgs, hs)
              : mullion::dxbc::convert_dxbc_tesselator_domain_shader(ds, FunctionName, hs, c.context, *c.module, pDomainShaderArgs);
  });
}

AIRCONV_API int SM50CompileGeometryPipelineVertex(
  sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pVertexShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return CompilePipelineStage(ppBitcode, ppError, false, [&](Compilation &c, bool &use_msad) {
    auto *vs = (mullion::dxbc::SM50ShaderInternal *)pVertexShader;
    use_msad = vs->shader_info.use_msad;
    return mullion::dxbc::convert_dxbc_vertex_for_geometry_shader(
        vs, FunctionName, (mullion::dxbc::SM50ShaderInternal *)pGeometryShader, c.context, *c.module, pVertexShaderArgs
    );
  });
}

AIRCONV_API int SM50CompileGeometryPipelineGeometry(
  sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pGeometryShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
) {
  return CompilePipelineStage(ppBitcode, ppError, false, [&](Compilation &c, bool &use_msad) {
    auto *vs = (mullion::dxbc::SM50ShaderInternal *)pVertexShader;
    auto *gs = (mullion::dxbc::SM50ShaderInternal *)pGeometryShader;
    use_msad = (gs ? gs : vs)->shader_info.use_msad;
    auto pso_data = mullion::dxbc::argument<SM50_SHADER_PSO_GEOMETRY_SHADER>(pGeometryShaderArgs);
    bool pass_through = pso_data && pso_data->pass_through;
    auto so = mullion::dxbc::argument<SM50_SHADER_STREAM_OUTPUT>(pGeometryShaderArgs);
    bool direct = so && !so->counting && SM50StreamOutputDirect(so->single_pass, gs != nullptr, pass_through);
    return gs ? mullion::dxbc::convert_dxbc_geometry_shader(gs, FunctionName, vs, c.context, *c.module, pGeometryShaderArgs)
           : pass_through
               ? mullion::dxbc::convert_pass_through_geometry_shader(vs, FunctionName, c.context, *c.module, pGeometryShaderArgs)
               : mullion::dxbc::convert_null_geometry_shader(
                     FunctionName, c.context, *c.module,
                     direct ? uint32_t(SM50_STREAM_OUTPUT_DIRECT_PAYLOAD_SIZE)
                            : SM50GeometryPayloadSize(
                                  pso_data ? pso_data->input_primitive : 0, pso_data && pso_data->strip_topology,
                                  vs->max_output_register
                              ),
                     mullion::dxbc::common_arguments(pGeometryShaderArgs).flags
                 );
  });
}

AIRCONV_API void SM50GetCompiledBitcode(
  sm50_bitcode_t pBitcode, SM50_COMPILED_BITCODE *pData
) {
  auto pBitcodeInternal = (SM50CompiledBitcodeInternal *)pBitcode;
  pData->Data = pBitcodeInternal->vec.data();
  pData->Size = pBitcodeInternal->vec.size();
}

AIRCONV_API void SM50DestroyBitcode(sm50_bitcode_t pBitcode) {
  auto pBitcodeInternal = (SM50CompiledBitcodeInternal *)pBitcode;
  delete pBitcodeInternal;
}

AIRCONV_API size_t SM50GetErrorMessage(sm50_error_t pError, char *pBuffer, size_t BufferSize) {
  auto pInternal = (SM50ErrorInternal *)pError;
  auto str_len = std::min(pInternal->buf.size(), BufferSize - 1);
  memcpy(pBuffer, pInternal->buf.data(), str_len);
  pBuffer[str_len] = '\0';
  return str_len;
}

AIRCONV_API void SM50FreeError(sm50_error_t pError) {
  if (pError == nullptr)
    return;
  auto pInternal = (SM50ErrorInternal *)pError;
  delete pInternal;
}
