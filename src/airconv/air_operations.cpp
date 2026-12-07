#include "air_operations.hpp"

namespace mullion::air {

static pvalue call_unpack_impl(
  AIRBuilderContext ctx, std::string op, pvalue src, llvm::Type *src_type, llvm::Type *dst_type
) {
  using namespace llvm;
  auto &context = ctx.llvm;
  auto &module = ctx.module;
  auto att = AttributeList::get(
      context, {{~0U, Attribute::get(context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(context, Attribute::AttrKind::MustProgress)},
                {~0U, Attribute::get(context, Attribute::AttrKind::NoFree)},
                {~0U, Attribute::get(context, Attribute::AttrKind::NoSync)},
                {~0U, llvm::air::ReadNoneAttribute(context)}}
  );
  auto fn = (module.getOrInsertFunction(
    "air.unpack." + op, llvm::FunctionType::get(dst_type, {src_type}, false),
    att
  ));
  return ctx.builder.CreateCall(fn, {src});
};

static pvalue load_from_device_buffer(
  AIRBuilderContext ctx, llvm::Type *value_type, pvalue base_addr, pvalue aligned_offset,
  uint32_t element_offset, uint32_t align
) {
  return ctx.builder.CreateAlignedLoad(
    value_type,
    ctx.builder.CreateConstGEP1_32(
      value_type,
      ctx.builder.CreateBitCast(
        // an offset is unsigned: as a 32-bit index it would be taken as signed
        ctx.builder.CreateGEP(ctx.types._byte, base_addr, {ctx.builder.CreateZExt(aligned_offset, ctx.types._long)}),
        value_type->getPointerTo((uint32_t)AddressSpace::device)
      ),
      element_offset
    ),
    llvm::MaybeAlign(align)
  );
};

static pvalue unpack_fvec4_from_addr(
  AIRBuilderContext ctx, MTLAttributeFormat format, pvalue base_addr, pvalue aligned_offset
) {
  auto &types = ctx.types;
  auto &builder = ctx.builder;

  if (format == MTLAttributeFormat::UShort4Normalized) {
    pvalue _xy = call_unpack_impl(ctx, 
        "unorm2x16.v2f32", load_from_device_buffer(ctx, types._int, base_addr, aligned_offset, 0, 2), types._int,
        types._float2
    );
    pvalue _zw = call_unpack_impl(ctx, 
        "unorm2x16.v2f32", load_from_device_buffer(ctx, types._int, base_addr, aligned_offset, 1, 2), types._int,
        types._float2
    );
    return builder.CreateShuffleVector(_xy, _zw, {0, 1, 2, 3});
  }
  if (format == MTLAttributeFormat::Short4Normalized) {
    pvalue _xy = call_unpack_impl(ctx, 
        "snorm2x16.v2f32", load_from_device_buffer(ctx, types._int, base_addr, aligned_offset, 0, 2), types._int,
        types._float2
    );
    pvalue _zw = call_unpack_impl(ctx, 
        "snorm2x16.v2f32", load_from_device_buffer(ctx, types._int, base_addr, aligned_offset, 1, 2), types._int,
        types._float2
    );
    return builder.CreateShuffleVector(_xy, _zw, {0, 1, 2, 3});
  }

  std::string op;
  llvm::Type *src_type = nullptr;
  uint32_t align = 0;
  llvm::Type *dst_type = nullptr;
  switch (format) {
  case MTLAttributeFormat::UCharNormalized:
    op = "unorm1x8.f32";
    src_type = types._byte;
    align = 1;
    dst_type = types._float;
    break;
  case MTLAttributeFormat::UChar2Normalized:
    op = "unorm2x8.v2f32";
    src_type = types._short;
    align = 1;
    dst_type = types._float2;
    break;
  case MTLAttributeFormat::UChar4Normalized:
  case MTLAttributeFormat::UChar4Normalized_BGRA:
  case MTLAttributeFormat::UChar4Normalized_BGRX:
    op = "unorm4x8.v4f32";
    src_type = types._int;
    align = 1;
    dst_type = types._float4;
    break;
  case MTLAttributeFormat::CharNormalized:
    op = "snorm1x8.f32";
    src_type = types._byte;
    align = 1;
    dst_type = types._float;
    break;
  case MTLAttributeFormat::Char2Normalized:
    op = "snorm2x8.v2f32";
    src_type = types._short;
    align = 1;
    dst_type = types._float2;
    break;
  case MTLAttributeFormat::Char4Normalized:
    op = "snorm4x8.v4f32";
    src_type = types._int;
    align = 1;
    dst_type = types._float4;
    break;
  case MTLAttributeFormat::UShortNormalized:
    op = "unorm1x16.f32";
    src_type = types._short;
    align = 2;
    dst_type = types._float;
    break;
  case MTLAttributeFormat::UShort2Normalized:
    op = "unorm2x16.v2f32";
    src_type = types._int;
    align = 2;
    dst_type = types._float2;
    break;
  case MTLAttributeFormat::ShortNormalized:
    op = "snorm1x16.f32";
    src_type = types._short;
    align = 2;
    dst_type = types._float;
    break;
  case MTLAttributeFormat::Short2Normalized:
    op = "snorm2x16.v2f32";
    src_type = types._int;
    align = 2;
    dst_type = types._float2;
    break;
  case MTLAttributeFormat::UInt1010102Normalized:
    op = "unorm.rgb10a2.v4f32";
    src_type = types._int;
    align = 4;
    dst_type = types._float4;
    break;
  case MTLAttributeFormat::Int1010102Normalized:
    assert(0 && "unused");
    // op = "unorm.rgb10a2.v4f32";
    // src_type = types._int;
    // align = 4;
    // dst_type = types._float4;
    break;
  case MTLAttributeFormat::FloatRG11B10:
    op = "unorm.rg11b10f.v3f32";
    src_type = types._int;
    align = 4;
    dst_type = types._float3;
    break;
  case MTLAttributeFormat::FloatRGB9E5:
    op = "unorm.rgb9e5.v3f32";
    src_type = types._int;
    align = 4;
    dst_type = types._float3;
    break;
  default:
    break;
  }
  assert(src_type && dst_type);
  pvalue ret = call_unpack_impl(ctx, 
    op,
    load_from_device_buffer(ctx, 
      src_type, base_addr, aligned_offset, 0, align
    ),
    src_type, dst_type
  );
  if (format == MTLAttributeFormat::UChar4Normalized_BGRA) {
    ret = builder.CreateShuffleVector(ret, {2, 1, 0, 3});
  }
  // X is no component, so alpha takes its default (D3D11.3 19.1.3.3)
  if (format == MTLAttributeFormat::UChar4Normalized_BGRX) {
    ret = builder.CreateShuffleVector(ret, {2, 1, 0, -1});
    ret = builder.CreateInsertElement(ret, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
  }
  if (dst_type == types._float) {
    ret = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._float4), ret, (int)0
    );
    ret = builder.CreateInsertElement(ret, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)1);
    ret = builder.CreateInsertElement(ret, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)2);
    ret = builder.CreateInsertElement(ret, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
  } else if (dst_type == types._float2) {
    ret = builder.CreateShuffleVector(ret, {0, 1, -1, -1});
    ret = builder.CreateInsertElement(ret, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)2);
    ret = builder.CreateInsertElement(ret, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
  } else if (dst_type == types._float3) {
    ret = builder.CreateShuffleVector(ret, {0, 1, 2, -1});
    ret = builder.CreateInsertElement(ret, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
  }
  return ret;
};

static pvalue pull_vec4_from_addr_checked(
  AIRBuilderContext ctx, MTLAttributeFormat format, pvalue base_addr, pvalue byte_offset
) {
  auto &types = ctx.types;
  auto &builder = ctx.builder;

  pvalue value = nullptr;

  switch (format) {
  case MTLAttributeFormat::Char:
    value = load_from_device_buffer(ctx, 
      types._byte, base_addr, byte_offset, 0, 1
    );
    value = builder.CreateSExt(value, types._int);
    value = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._int4), value, (int)0
    );
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)1);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::Char2:
    value = load_from_device_buffer(ctx, 
      types._char2, base_addr, byte_offset, 0, 1
    );
    value = builder.CreateSExt(value, types._int2);
    value = builder.CreateShuffleVector(value, {0, 1, -1, -1});
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::Char4:
    value = load_from_device_buffer(ctx, 
      types._char4, base_addr, byte_offset, 0, 1
    );
    value = builder.CreateSExt(value, types._int4);
    break;
  case MTLAttributeFormat::UChar:
    value = load_from_device_buffer(ctx, 
      types._byte, base_addr, byte_offset, 0, 1
    );
    value = builder.CreateZExt(value, types._int);
    value = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._int4), value, (int)0
    );
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)1);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::UChar2:
    value = load_from_device_buffer(ctx, 
      types._char2, base_addr, byte_offset, 0, 1
    );
    value = builder.CreateZExt(value, types._int2);
    value = builder.CreateShuffleVector(value, {0, 1, -1, -1});
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::UChar4:
    value = load_from_device_buffer(ctx, 
      types._char4, base_addr, byte_offset, 0, 1
    );
    value = builder.CreateZExt(value, types._int4);
    break;
  case MTLAttributeFormat::UInt1010102: {
    auto packed = builder.CreateVectorSplat(4, load_from_device_buffer(ctx, types._int, base_addr, byte_offset, 0, 4));
    auto field = [&](uint32_t c) { return builder.getInt32(c); };
    value = builder.CreateAnd(
        builder.CreateLShr(packed, llvm::ConstantVector::get({field(0), field(10), field(20), field(30)})),
        llvm::ConstantVector::get({field(0x3ff), field(0x3ff), field(0x3ff), field(0x3)})
    );
    break;
  }
  case MTLAttributeFormat::Short:
    value = load_from_device_buffer(ctx, 
      types._short, base_addr, byte_offset, 0, 2
    );
    value = builder.CreateSExt(value, types._int);
    value = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._int4), value, (int)0
    );
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)1);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::Short2:
    value = load_from_device_buffer(ctx, 
      types._short2, base_addr, byte_offset, 0, 2
    );
    value = builder.CreateSExt(value, types._int2);
    value = builder.CreateShuffleVector(value, {0, 1, -1, -1});
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::Short4:
    value = load_from_device_buffer(ctx, 
      types._short4, base_addr, byte_offset, 0, 2
    );
    value = builder.CreateSExt(value, types._int4);
    break;
  case MTLAttributeFormat::UShort:
    value = load_from_device_buffer(ctx, 
      types._short, base_addr, byte_offset, 0, 2
    );
    value = builder.CreateZExt(value, types._int);
    value = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._int4), value, (int)0
    );
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)1);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::UShort2:
    value = load_from_device_buffer(ctx, 
      types._short2, base_addr, byte_offset, 0, 2
    );
    value = builder.CreateZExt(value, types._int2);
    value = builder.CreateShuffleVector(value, {0, 1, -1, -1});
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::UShort4:
    value = load_from_device_buffer(ctx, 
      types._short4, base_addr, byte_offset, 0, 2
    );
    value = builder.CreateZExt(value, types._int4);
    break;
  case MTLAttributeFormat::Half:
    value = load_from_device_buffer(ctx, 
      types._half, base_addr, byte_offset, 0, 2
    );
    value = ctx.air.CreateConvertToFloat(value);
    value = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._float4), value, (int)0
    );
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)1);
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)2);
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
    break;
  case MTLAttributeFormat::Half2:
    value = load_from_device_buffer(ctx, 
      types._half2, base_addr, byte_offset, 0, 2
    );
    value = ctx.air.CreateConvertToFloat(value);
    value = builder.CreateShuffleVector(value, {0, 1, -1, -1});
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)2);
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
    break;
  case MTLAttributeFormat::Half4:
    value = load_from_device_buffer(ctx, 
      types._half4, base_addr, byte_offset, 0, 2
    );
    value = ctx.air.CreateConvertToFloat(value);
    break;
  case MTLAttributeFormat::Float:
    value = load_from_device_buffer(ctx, 
      types._float, base_addr, byte_offset, 0, 4
    );
    value = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._float4), value, (int)0
    );
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)1);
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)2);
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
    break;
  case MTLAttributeFormat::Float2:
    value = load_from_device_buffer(ctx, 
      types._float2, base_addr, byte_offset, 0, 4
    );
    value = builder.CreateShuffleVector(value, {0, 1, -1, -1});
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(0)}), (int)2);
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
    break;
  case MTLAttributeFormat::Float3:
    value = load_from_device_buffer(ctx, 
      types._float3, base_addr, byte_offset, 0, 4
    );
    value = builder.CreateShuffleVector(value, {0, 1, 2, -1});
    value = builder.CreateInsertElement(value, llvm::ConstantFP::get(ctx.llvm, llvm::APFloat{float(1)}), (int)3);
    break;
  case MTLAttributeFormat::Float4:
    value = load_from_device_buffer(ctx, 
      types._float4, base_addr, byte_offset, 0, 4
    );
    break;
  case MTLAttributeFormat::UInt:
  case MTLAttributeFormat::Int:
    value = load_from_device_buffer(ctx, 
      types._int, base_addr, byte_offset, 0, 4
    );
    value = builder.CreateInsertElement(
      llvm::PoisonValue::get(types._int4), value, (int)0
    );
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)1);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::UInt2:
  case MTLAttributeFormat::Int2:
    value = load_from_device_buffer(ctx, 
      types._int2, base_addr, byte_offset, 0, 4
    );
    value = builder.CreateShuffleVector(value, {0, 1, -1, -1});
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(0), (int)2);
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::UInt3:
  case MTLAttributeFormat::Int3:
    value = load_from_device_buffer(ctx, 
      types._int3, base_addr, byte_offset, 0, 4
    );
    value = builder.CreateShuffleVector(value, {0, 1, 2, -1});
    value = builder.CreateInsertElement(value, ctx.builder.getInt32(1), (int)3);
    break;
  case MTLAttributeFormat::UInt4:
  case MTLAttributeFormat::Int4:
    value = load_from_device_buffer(ctx, 
      types._int4, base_addr, byte_offset, 0, 4
    );
    break;
  case MTLAttributeFormat::UCharNormalized:
  case MTLAttributeFormat::UChar2Normalized:
  case MTLAttributeFormat::UChar4Normalized:
  case MTLAttributeFormat::UChar4Normalized_BGRA:
  case MTLAttributeFormat::UChar4Normalized_BGRX:
  case MTLAttributeFormat::CharNormalized:
  case MTLAttributeFormat::Char2Normalized:
  case MTLAttributeFormat::Char4Normalized:
  case MTLAttributeFormat::UShortNormalized:
  case MTLAttributeFormat::UShort2Normalized:
  case MTLAttributeFormat::UShort4Normalized:
  case MTLAttributeFormat::ShortNormalized:
  case MTLAttributeFormat::Short2Normalized:
  case MTLAttributeFormat::Short4Normalized:
  case MTLAttributeFormat::FloatRG11B10:
  case MTLAttributeFormat::FloatRGB9E5:
  case MTLAttributeFormat::Int1010102Normalized:
  case MTLAttributeFormat::UInt1010102Normalized:
    value = unpack_fvec4_from_addr(ctx, format, base_addr, byte_offset);
    break;
  case MTLAttributeFormat::Invalid:
    break;
  }
  assert(value);

  return value;
};

// an element of a vertex buffer of `length` bytes. a buffer that is not bound reads as 0 in every component (D3D11.3
// 8.20); an element that does not lie in its buffer reads as 0 in the components its format has and as the defaults
// in the others (8.19.2), which is what its decoding makes of zeros
pvalue pull_vec4_from_addr(
  AIRBuilderContext ctx, MTLAttributeFormat format, pvalue base_addr, pvalue byte_offset, pvalue length
) {
  using namespace llvm;
  auto &context = ctx.llvm;
  auto &builder = ctx.builder;

  auto current = builder.GetInsertBlock();

  auto is_null_binding = builder.CreateICmpEQ(
    builder.CreatePtrToInt(base_addr, ctx.types._long), builder.getInt64(0)
  );

  auto pull_vertex =
    llvm::BasicBlock::Create(context, "", current->getParent());
  auto continuation =
    llvm::BasicBlock::Create(context, "", current->getParent());

  builder.CreateCondBr(is_null_binding, continuation, pull_vertex);
  builder.SetInsertPoint(pull_vertex);

  // the decoding reads at the element's place, or at the buffer's start when the element is not inside, and what it
  // loads is then zeros; whether it is inside is known once the decoding has said how far it reads
  auto offset = SelectInst::Create(builder.getTrue(), byte_offset, builder.getInt32(0));
  builder.Insert(offset);
  auto value = pull_vec4_from_addr_checked(ctx, format, base_addr, offset);

  auto &layout = ctx.module.getDataLayout();
  uint64_t size = 0;
  SmallVector<LoadInst *, 4> loads;
  for (auto &inst : *pull_vertex) {
    auto load = dyn_cast<LoadInst>(&inst);
    if (!load)
      continue;
    APInt at(layout.getIndexTypeSizeInBits(load->getPointerOperandType()), 0);
    load->getPointerOperand()->stripAndAccumulateConstantOffsets(layout, at, true);
    size = std::max<uint64_t>(size, at.getZExtValue() + layout.getTypeStoreSize(load->getType()));
    loads.push_back(load);
  }
  IRBuilder<> before(offset);
  auto inside = before.CreateICmpULE(
    before.CreateAdd(before.CreateZExt(byte_offset, ctx.types._long), before.getInt64(size)),
    before.CreateZExt(length, ctx.types._long)
  );
  offset->setCondition(inside);
  for (auto load : loads) {
    auto loaded = SelectInst::Create(inside, load, Constant::getNullValue(load->getType()));
    loaded->insertAfter(load);
    load->replaceAllUsesWith(loaded);
    loaded->setTrueValue(load);
    // a format that is decoded by its load alone
    if (value == load)
      value = loaded;
  }

  builder.CreateBr(continuation);
  builder.SetInsertPoint(continuation);

  auto phi = builder.CreatePHI(value->getType(), 2);
  phi->addIncoming(ConstantAggregateZero::get(value->getType()), current);
  phi->addIncoming(value, pull_vertex);

  return phi;
};

}; // namespace mullion::air