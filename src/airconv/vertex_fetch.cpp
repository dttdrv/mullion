#include "vertex_fetch.hpp"

namespace mullion::air {

namespace {
// how an element lies in its buffer: components of `bits` each, or for Packed a word of `bits` that holds them all.
// Metal's unpacking is named for a word it has one for
struct Form {
  enum Kind : uint8_t { SInt, UInt, Real, SNorm, UNorm, Packed } kind;
  uint8_t bits, components;
  const char *unpack = nullptr;

  uint32_t
  bytes() const {
    return bits / 8 * (kind == Packed ? 1 : components);
  }
};

Form
form_of(WMTAttributeFormat format) {
  switch (format) {
  case WMTAttributeFormatChar: return {Form::SInt, 8, 1};
  case WMTAttributeFormatChar2: return {Form::SInt, 8, 2};
  case WMTAttributeFormatChar4: return {Form::SInt, 8, 4};
  case WMTAttributeFormatUChar: return {Form::UInt, 8, 1};
  case WMTAttributeFormatUChar2: return {Form::UInt, 8, 2};
  case WMTAttributeFormatUChar4: return {Form::UInt, 8, 4};
  case WMTAttributeFormatShort: return {Form::SInt, 16, 1};
  case WMTAttributeFormatShort2: return {Form::SInt, 16, 2};
  case WMTAttributeFormatShort4: return {Form::SInt, 16, 4};
  case WMTAttributeFormatUShort: return {Form::UInt, 16, 1};
  case WMTAttributeFormatUShort2: return {Form::UInt, 16, 2};
  case WMTAttributeFormatUShort4: return {Form::UInt, 16, 4};
  case WMTAttributeFormatInt: return {Form::SInt, 32, 1};
  case WMTAttributeFormatInt2: return {Form::SInt, 32, 2};
  case WMTAttributeFormatInt3: return {Form::SInt, 32, 3};
  case WMTAttributeFormatInt4: return {Form::SInt, 32, 4};
  case WMTAttributeFormatUInt: return {Form::UInt, 32, 1};
  case WMTAttributeFormatUInt2: return {Form::UInt, 32, 2};
  case WMTAttributeFormatUInt3: return {Form::UInt, 32, 3};
  case WMTAttributeFormatUInt4: return {Form::UInt, 32, 4};
  case WMTAttributeFormatHalf: return {Form::Real, 16, 1};
  case WMTAttributeFormatHalf2: return {Form::Real, 16, 2};
  case WMTAttributeFormatHalf4: return {Form::Real, 16, 4};
  case WMTAttributeFormatFloat: return {Form::Real, 32, 1};
  case WMTAttributeFormatFloat2: return {Form::Real, 32, 2};
  case WMTAttributeFormatFloat3: return {Form::Real, 32, 3};
  case WMTAttributeFormatFloat4: return {Form::Real, 32, 4};
  case WMTAttributeFormatCharNormalized: return {Form::SNorm, 8, 1};
  case WMTAttributeFormatChar2Normalized: return {Form::SNorm, 8, 2};
  case WMTAttributeFormatChar4Normalized: return {Form::SNorm, 8, 4};
  case WMTAttributeFormatUCharNormalized: return {Form::UNorm, 8, 1};
  case WMTAttributeFormatUChar2Normalized: return {Form::UNorm, 8, 2};
  case WMTAttributeFormatUChar4Normalized:
  case WMTAttributeFormatUChar4Normalized_BGRA:
  case WMTAttributeFormatUChar4Normalized_BGRX: return {Form::UNorm, 8, 4};
  case WMTAttributeFormatShortNormalized: return {Form::SNorm, 16, 1};
  case WMTAttributeFormatShort2Normalized: return {Form::SNorm, 16, 2};
  case WMTAttributeFormatShort4Normalized: return {Form::SNorm, 16, 4};
  case WMTAttributeFormatUShortNormalized: return {Form::UNorm, 16, 1};
  case WMTAttributeFormatUShort2Normalized: return {Form::UNorm, 16, 2};
  case WMTAttributeFormatUShort4Normalized: return {Form::UNorm, 16, 4};
  case WMTAttributeFormatUInt1010102: return {Form::Packed, 32, 4};
  case WMTAttributeFormatUInt1010102Normalized: return {Form::Packed, 32, 4, "unorm.rgb10a2.v4f32"};
  case WMTAttributeFormatFloatRG11B10: return {Form::Packed, 32, 3, "unorm.rg11b10f.v3f32"};
  case WMTAttributeFormatFloatRGB9E5: return {Form::Packed, 32, 3, "unorm.rgb9e5.v3f32"};
  default: llvm_unreachable("not a format of a vertex element");
  }
}
} // namespace

// a buffer that is not bound reads as 0 in every component (D3D11.3 8.20); an element that does not lie in its buffer
// reads as 0 in the components its format has and as the defaults in the others (8.19.2), which is what its decoding
// makes of zeros
llvm::Value *
FetchVertexElement(
    llvm::air::AIRBuilder &air, AirType &types, WMTAttributeFormat format, llvm::Value *buffer, llvm::Value *offset,
    llvm::Value *length, llvm::Value *table
) {
  using namespace llvm;
  auto &builder = air.builder;
  auto form = form_of(format);
  auto wide = [](Type *type, uint32_t count) -> Type * { return count > 1 ? FixedVectorType::get(type, count) : type; };

  // no element is larger than an entry of the table, so an unbound slot reads the table's first one and drops it: a
  // branch would keep Metal from fetching the elements together
  auto bound = builder.CreateIsNotNull(buffer);
  buffer = builder.CreateSelect(
      bound, buffer, builder.CreateIntToPtr(builder.CreatePtrToInt(table, types._long), buffer->getType())
  );
  auto inside = builder.CreateAnd(
      bound,
      builder.CreateICmpULE(
          builder.CreateAdd(builder.CreateZExt(offset, types._long), builder.getInt64(form.bytes())),
          builder.CreateZExt(length, types._long)
      )
  );
  // an offset is unsigned: as a 32-bit index it would be taken as signed
  auto element = builder.CreateGEP(
      types._byte, buffer, builder.CreateZExt(builder.CreateSelect(inside, offset, builder.getInt32(0)), types._long)
  );
  auto load = [&](Type *type, uint32_t index = 0) {
    auto place = builder.CreateConstGEP1_32(type, element, index);
    return builder.CreateSelect(
        inside, builder.CreateAlignedLoad(type, place, MaybeAlign(form.bits / 8)), Constant::getNullValue(type)
    );
  };
  auto unpack = [&](const Twine &name, Value *word, uint32_t components) {
    auto &context = builder.getContext();
    auto attributes = AttributeList::get(
        context, {{~0U, Attribute::get(context, Attribute::AttrKind::NoUnwind)},
                  {~0U, Attribute::get(context, Attribute::AttrKind::WillReturn)},
                  {~0U, Attribute::get(context, Attribute::AttrKind::MustProgress)},
                  {~0U, Attribute::get(context, Attribute::AttrKind::NoFree)},
                  {~0U, Attribute::get(context, Attribute::AttrKind::NoSync)},
                  {~0U, llvm::air::ReadNoneAttribute(context)}}
    );
    auto type = FunctionType::get(wide(types._float, components), {word->getType()}, false);
    return builder.CreateCall(
        builder.GetInsertBlock()->getModule()->getOrInsertFunction(("air.unpack." + name).str(), type, attributes), {word}
    );
  };

  Value *value;
  switch (form.kind) {
  case Form::SInt:
  case Form::UInt:
    value = builder.CreateIntCast(
        load(wide(builder.getIntNTy(form.bits), form.components)), wide(types._int, form.components),
        form.kind == Form::SInt
    );
    break;
  case Form::Real:
    value = load(wide(form.bits == 16 ? types._half : types._float, form.components));
    if (form.bits == 16)
      value = air.CreateConvertToFloat(value);
    break;
  case Form::SNorm:
  case Form::UNorm: {
    // Metal unpacks 32 bits at most
    uint32_t words = form.bytes() > 4 ? 2 : 1, held = form.components / words;
    auto name = (form.kind == Form::SNorm ? "snorm" : "unorm") + std::to_string(held) + "x" + std::to_string(form.bits) +
                (held > 1 ? ".v" + std::to_string(held) : ".") + "f32";
    auto word = [&](uint32_t index) {
      return unpack(name, load(builder.getIntNTy(form.bits * held), index), held);
    };
    value = word(0);
    if (words > 1)
      value = builder.CreateShuffleVector(value, word(1), {0, 1, 2, 3});
    break;
  }
  case Form::Packed: {
    auto word = load(types._int);
    if (form.unpack) {
      value = unpack(form.unpack, word, form.components);
    } else {
      auto each = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        return ConstantVector::get({builder.getInt32(a), builder.getInt32(b), builder.getInt32(c), builder.getInt32(d)});
      };
      value = builder.CreateAnd(
          builder.CreateLShr(builder.CreateVectorSplat(4, word), each(0, 10, 20, 30)), each(0x3ff, 0x3ff, 0x3ff, 3)
      );
    }
    break;
  }
  }

  auto components = form.components;
  if (format == WMTAttributeFormatUChar4Normalized_BGRA)
    value = builder.CreateShuffleVector(value, {2, 1, 0, 3});
  // X is no component, so alpha takes its default (D3D11.3 19.1.3.3)
  if (format == WMTAttributeFormatUChar4Normalized_BGRX)
    value = builder.CreateShuffleVector(value, {2, 1, 0}), components = 3;

  // what the format does not have is (0, 0, 1) from y on (19.1)
  auto scalar = value->getType()->getScalarType();
  auto zero = Constant::getNullValue(scalar);
  auto one = scalar->isFloatTy() ? ConstantFP::get(scalar, 1) : ConstantInt::get(scalar, 1);
  if (components == 1)
    value = builder.CreateInsertElement(PoisonValue::get(wide(scalar, 4)), value, uint64_t(0));
  else if (components < 4)
    value = builder.CreateShuffleVector(value, {0, 1, components > 2 ? 2 : -1, -1});
  for (uint64_t c = components; c < 4; c++)
    value = builder.CreateInsertElement(value, c == 3 ? one : zero, c);

  // the one default that is not 0, w's 1, is not given for an unbound slot (8.20)
  return builder.CreateInsertElement(
      value, builder.CreateSelect(bound, builder.CreateExtractElement(value, uint64_t(3)), zero), uint64_t(3)
  );
}

} // namespace mullion::air
