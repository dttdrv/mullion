
#pragma once
#include "../air_typed.hpp"

#include "../airconv_public.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"

namespace llvm::air {

static_assert(LLVM_VERSION_MAJOR == 23, "Mullion requires LLVM 23");

inline Attribute
ReadNoneAttribute(LLVMContext &Context) {
  return Attribute::getWithMemoryEffects(Context, MemoryEffects::none());
}

struct sample_level {
  Value *lod;
};

struct sample_min_lod_clamp {
  Value *lod;
};

struct sample_bias {
  Value *bias;
};

class Texture {
public:
  enum ResourceKind {
    texture_buffer,
    texture1d,
    texture1d_array,
    texture2d,
    texture2d_array,
    texture3d,
    texturecube,
    texturecube_array,
    texture2d_ms,
    texture2d_ms_array,
    depth2d,
    depth2d_array,
    depthcube,
    depthcube_array,
    depth_2d_ms,
    depth_2d_ms_array,
    // woops, some mistakes made before
    texture_1d = texture1d,
    texture_1d_array = texture1d_array,
    texture_2d = texture2d,
    texture_2d_array = texture2d_array,
    texture_3d = texture3d,
    texture_cube = texturecube,
    texture_cube_array = texturecube_array,
    texture_2d_ms = texture2d_ms,
    texture_2d_ms_array = texture2d_ms_array,
    depth_2d = depth2d,
    depth_2d_array = depth2d_array,
    depth_cube = depthcube,
    depth_cube_array = depthcube_array,
    depth2d_ms = depth_2d_ms,
    depth2d_ms_array = depth_2d_ms_array,
    last_resource_kind = depth2d_ms_array,
  };

  enum SampleType {
    sample_float,
    sample_int,
    sample_uint,
    sample_half,
  };

  enum MemoryAccess {
    access_sample,
    access_read,
    access_write,
    acesss_readwrite,
  };

  enum Query {
    width,
    height,
    depth,
    array_length,
    num_mip_levels,
    num_samples,
  };

  enum ResourceKind kind;
  enum SampleType sample_type;
  enum MemoryAccess memory_access;
  Value *SingleSample = nullptr;
  // true where each of a multisample texture's samples stands for two of D3D's (SM50_TEXTURE_MULTISAMPLE_METADATA_PAIRED)
  Value *Paired = nullptr;
  // true where the texture stands for an unbound one (SM50_TEXTURE_METADATA_UNBOUND): what it answers is dropped
  Value *Unbound = nullptr;
  // a multisample texture's plane count, nonzero where it is a 2D array of a layer per slice and sample, read where
  // SingleSample holds (SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT)
  Value *Planes = nullptr;
};

enum class Signedness { DontCare, Signed, Unsigned };

enum class MemFlags {
  None = 0,
  Device = 1,
  Threadgroup = 2,
  Texture = 4,
  ObjectData = 16, // MSL mem_flags::mem_object_data
};

enum class ThreadScope {
  Thread = 0,
  Threadgroup = 1,
  Device = 2,
  Simdgroup = 4,
};

struct TextureOperationInfo {
  const char *air_symbol_suffix;
  bool is_array;
  uint8_t coord_dimension;
  bool is_cube;
  bool is_depth;
  bool is_ms;
  bool is_mipmaped;
};

class AIRBuilder {
public:
  AIRBuilder(IRBuilderBase &ir_builder, raw_ostream &debug) : builder(ir_builder), debug(debug) {}

  AIRBuilder(SM50_SHADER_FLAG flags, IRBuilderBase &ir_builder, raw_ostream &debug) :
      builder(ir_builder),
      debug(debug),
      flags(flags) {}

  // whether the shader was compiled with `flag`
  bool
  Has(SM50_SHADER_FLAG flag) const {
    return flags & flag;
  }

  /* Texture Operations */

  std::pair<Value *, Value *>
  CreateSample(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, const int32_t Offset[3]
  ) {
    return CreateSampleCommon(Texture, Handle, Sampler, Coord, ArrayIndex, Offset, false, getFloat(0), getFloat(0));
  }

  std::pair<Value *, Value *>
  CreateSample(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, const int32_t Offset[3],
      sample_level Level
  ) {
    return CreateSampleCommon(Texture, Handle, Sampler, Coord, ArrayIndex, Offset, true, Level.lod, getFloat(0));
  }

  std::pair<Value *, Value *>
  CreateSample(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, const int32_t Offset[3],
      sample_bias Bias
  ) {
    return CreateSampleCommon(Texture, Handle, Sampler, Coord, ArrayIndex, Offset, false, Bias.bias, getFloat(0));
  }

  std::pair<Value *, Value *>
  CreateSample(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, const int32_t Offset[3],
      sample_bias Bias, sample_min_lod_clamp MinLOD
  ) {
    return CreateSampleCommon(Texture, Handle, Sampler, Coord, ArrayIndex, Offset, false, Bias.bias, MinLOD.lod);
  }

  std::pair<Value *, Value *>
  CreateSample(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, const int32_t Offset[3],
      sample_min_lod_clamp MinLOD
  ) {
    return CreateSampleCommon(Texture, Handle, Sampler, Coord, ArrayIndex, Offset, false, getFloat(0), MinLOD.lod);
  }

  std::pair<Value *, Value *>
  CreateSampleCmp(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
      const int32_t Offset[3], sample_bias Bias, sample_min_lod_clamp MinLOD
  ) {
    return CreateSampleCmpCommon(
        Texture, Handle, Sampler, Coord, ArrayIndex, Reference, Offset, false, Bias.bias, MinLOD.lod
    );
  }

  std::pair<Value *, Value *>
  CreateSampleCmp(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
      const int32_t Offset[3], sample_level Level
  ) {
    return CreateSampleCmpCommon(
        Texture, Handle, Sampler, Coord, ArrayIndex, Reference, Offset, true, Level.lod, getFloat(0)
    );
  }

  std::pair<Value *, Value *>
  CreateSampleGrad(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *DerivX,
      Value *DerivY, const int32_t Offset[3]
  ) {
    return CreateSampleGrad(Texture, Handle, Sampler, Coord, ArrayIndex, DerivX, DerivY, getFloat(0), Offset);
  }

  // with a `Reference`, the sample compares it
  std::pair<Value *, Value *> CreateSampleGrad(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *DerivX,
      Value *DerivY, Value *MinLOD, const int32_t Offset[3], Value *Reference = nullptr
  );

  Value *CreateAtomicRMW(
      const Texture &Texture, Value *Handle, AtomicRMWInst::BinOp Op, Value *Pos, Value *ValVec4,
      Value *ArrayIndex = nullptr
  );

  std::pair<Value *, Value *> CreateRead(
      const Texture &Texture, Value *Handle, Value *Pos, Value *ArrayIndex, Value *SampleIndexOrCubeFace, Value *Level,
      bool DeviceCoherent = false
  );

  CallInst *CreateWrite(
      const Texture &Texture, Value *Handle, Value *Pos, Value *ArrayIndex, Value *CubeFace, Value *Level,
      Value *ValVec4, bool DeviceCoherent = false
  );

  std::pair<Value *, Value *> CreateAtomicCmpXchg(
      const Texture &Texture, Value *Handle, Value *Pos, Value *CmpVec4, Value *NewVec4, Value *ArrayIndex = nullptr
  );

  std::pair<Value *, Value *>
  CreateGather(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, const int32_t Offset[3],
      Value *Component
  ) {
    return CreateGather(Texture, Handle, Sampler, Coord, ArrayIndex, GetOffset(Texture, Offset), Component);
  }

  std::pair<Value *, Value *> CreateGather(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Offset,
      Value *Component
  );

  std::pair<Value *, Value *>
  CreateGatherCompare(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
      const int32_t Offset[3]
  ) {
    return CreateGatherCompare(Texture, Handle, Sampler, Coord, ArrayIndex, Reference, GetOffset(Texture, Offset));
  }

  std::pair<Value *, Value *> CreateGatherCompare(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
      Value *Offset
  );

  Value *CreateTextureQuery(const Texture &Texture, Value *Handle, Texture::Query Query, Value *Level);

  /**
  \returns (float clamped_lod, float unclamped_lod)
  */
  std::pair<Value *, Value *> CreateCalculateLOD(const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord);

  CallInst *CreateTextureFence(const Texture &Texture, Value *Handle);

  /* Fragment Shader */

  Value *CreateGetNumSamples();

  Value *CreateSamplePos(Value *SampleCount, Value *Index);
  Value *CreateRasterizerSamplePos(Value *Index);
  Value *CreateForcedSamplePos(Value *Index);

  // the raster samples as D3D numbers them where each stands for two (PairedSamples): its count, a sample index or
  // coverage mask of Metal's as D3D's, and D3D's as Metal's
  Value *CreateD3DSampleCount();
  Value *D3DSampleIndex(Value *Index);
  Value *MetalSampleIndex(Value *Index);
  Value *D3DCoverage(Value *Mask);
  Value *MetalCoverage(Value *Mask);

  Value *CreateDerivative(Value *Val, bool YAxis);

  CallInst *CreateDiscard();

  /* Compute Shader */

  CallInst *CreateBarrier(MemFlags Flags, bool SimdGroup = false);

  CallInst *CreateAtomicFence(MemFlags Flags, ThreadScope Scope, bool Relaxed = false);

  /* Math */

  Value *CreateFMA(Value *X, Value *Y, Value *Z);

  Value *CreateDotProduct(Value *LHS, Value *RHS);

  Value *CreateCountZero(Value *Val, bool TrailingZero);

  /* Miscs */

  Value *CreateConvertToFloat(Value *Val, Signedness SrcSign = Signedness::Signed);
  Value *CreateConvertToHalf(Value *Val, Signedness SrcSign = Signedness::Signed);
  // a float or half as an integer of `Bits` bits by Direct3D's rule: rounded toward zero, clamped to the integer's
  // range, and 0 for a NaN (D3D11.3 22.13.3 ftoi, 22.13.4 ftou, which define it for 32 bits)
  Value *CreateConvertToInteger(Value *Val, Signedness Sign, uint32_t Bits = 32);
  Value *
  CreateConvertToSigned(Value *Val) {
    return CreateConvertToInteger(Val, Signedness::Signed);
  }
  Value *
  CreateConvertToUnsigned(Value *Val) {
    return CreateConvertToInteger(Val, Signedness::Unsigned);
  }

  CallInst *CreateDeviceCoherentLoad(Type *Ty, Value *Ptr);
  CallInst *CreateDeviceCoherentStore(Value *Val, Value *Ptr);
  // while set, what the shader would write to resources is not built, and its atomics leave memory as they find it:
  // a stream output draw's first pass runs the shader for its counts alone
  bool DiscardWrites = false;
  // a pixel shader's flag of whether its run still writes memory, which a discard clears
  Value *Live = nullptr;
  // a pixel shader's software helper-lane flag, initialized from input coverage and set by CreateDiscard
  // (Apple8/M2 AGX does not order air.simd_is_helper_thread() with air.discard_fragment())
  Value *Helper = nullptr;
  // SM 6.7's programmable offsets: an int3 of a sample's texel offsets computed at run time, which its operations take
  // in place of their immediate ones while it is set
  Value *TexelOffsets = nullptr;
  // a pixel shader's render target samples all lie at the pixel center (D3D11.3 19.2.4.1)
  bool CenteredSamples = false;
  // each of a pixel shader's raster samples stands for two of D3D's (SM50_SHADER_PSO_PIXEL_SHADER_DATA paired_samples)
  bool PairedSamples = false;
  // a pixel shader of a target-independent rasterizer rasterizes one sample, and evaluates its inputs at the samples
  // of the pattern of this count instead (SM50_SHADER_PSO_PIXEL_SHADER_DATA forced_samples), 0 for none
  uint32_t ForcedSamples = 0;
  // the sample count and the positions of a programmed one (SM50_SAMPLE_PATTERN), a count of 0 for none
  Value *ProgrammedSamples = nullptr, *ProgrammedPattern = nullptr;
  // a pixel shader's covered samples and the state's sample mask, where D3D takes a centroid among the covered samples
  // in the mask (D3D11.3 3.5.5) and Metal among all covered: null where they agree
  Value *CentroidCoverage = nullptr, *CentroidMask = nullptr;
  // what a rasterized position's x and y are multiplied by (SM50_BINDING_INDEX_RASTER_SCALE), null for none
  Value *RasterScale = nullptr;
  // a view instanced draw's view (SM50_VIEW_INSTANCE), and in the stage before the rasterizer its location, which the
  // render target array index and viewport index a mesh sets add (CreateSetMeshRenderTargetArrayIndex): null for none
  Value *ViewID = nullptr, *ViewLayer = nullptr, *ViewViewport = nullptr;
  // a stage whose primitives are made of vertices any of its threads made keeps the two, by the vertex, in threadgroup
  // arrays instead (convert_dxbc_tesselator_domain_shader): null for a stage that sets its primitives' own
  Value *VertexLayers = nullptr, *VertexViewports = nullptr;
  // whether the device has Metal's 64-bit atomic minimum and maximum (CreateAtomicMinMax64)

  /* Pull-based Interpolation */

  Value *CreateInterpolateAtCenter(Value *Interpoant, bool Perspective);

  Value *CreateInterpolateAtCentroid(Value *Interpoant, bool Perspective);

  // the sample D3D takes a centroid at among `Coverage`'s samples in `Mask` (D3D11.3 3.5.5): whether it is the center,
  // and else which one
  std::pair<Value *, Value *> CreateCentroidSample(Value *Coverage, Value *Mask);

  // where D3D takes a centroid, as an offset from the pixel's center, of the pixel's covered samples (or
  // CentroidCoverage's, where it is set)
  Value *CreateCentroidOffset(Value *Coverage);

  Value *CreateInterpolateAtSample(Value *Interpoant, Value *SampleIndex, bool Perspective);

  Value *CreateInterpolateAtOffset(Value *Interpoant, Value *Offset, bool Perspective);

  // a vertex_value input's value of type `Ty` (a float, or an unsigned integer) at the primitive's vertex `Index`
  Value *CreateGetVertexValue(Value *VertexValue, Type *Ty, Value *Index);

  /* Object Shader */

  CallInst *CreateSetMeshProperties(Value *GridSizeVec3);

  /* Mesh Shader */

  Instruction *CreateSetMeshRenderTargetArrayIndex(Value *Vertex, Value *ArrayIndex);

  Instruction *CreateSetMeshViewportArrayIndex(Value *Vertex, Value *ArrayIndex);
  CallInst *CreateSetMeshPrimitiveID(Value *Primitive, Value *ID);
  CallInst *CreateSetMeshPrimitiveCulled(Value *Primitive, Value *Culled);

  CallInst *CreateSetMeshPosition(Value *Vertex, Value *Position);

  CallInst *CreateSetMeshClipDistance(Value *Vertex, Value *Index, Value *Value);

  CallInst *CreateSetMeshVertexData(Value *Vertex, Value *DataIndex, Value *DataValue);

  CallInst *
  CreateSetMeshVertexData(Value *Vertex, uint32_t DataIndex, Value *DataValue) {
    return CreateSetMeshVertexData(Vertex, getInt(DataIndex), DataValue);
  }

  CallInst *CreateSetMeshPrimitiveData(Value *Primitive, Value *DataIndex, Value *DataValue);

  CallInst *CreateSetMeshIndex(Value *Index, Value *Vertex);

  CallInst *CreateSetMeshPrimitiveCount(Value *Count);

  CallInst *CreateSetMeshPointSize(Value *Vertex, Value *Size);

  enum FPUnOp {
    saturate,
    log2,
    exp2,
    sqrt,
    rsqrt,
    fract,
    rint,
    floor,
    ceil,
    trunc,
    cos,
    sin,
    fabs,
    tan,
    acos,
    asin,
    atan,
    cosh,
    sinh,
    tanh,
  };

  Value *CreateFPUnOp(FPUnOp Op, Value *Operand, bool FastVariant = true);

  // the classes of IEEE 754 that DXIL's IsNaN, IsInf, IsFinite and IsNormal ask for (DXIL.rst, "Unary operations").
  // each is read from the value's bits, of any width, which no floating-point setting of a compiler can fold as it
  // can a comparison with an infinity
  enum class FPClass { nan, infinite, finite, normal };
  Value *CreateIsFPClass(FPClass Class, Value *Operand);
  Value *
  CreateIsNaN(Value *Operand) {
    return CreateIsFPClass(FPClass::nan, Operand);
  }

  enum FPBinOp {
    fmax,
    fmin,
  };

  Value *CreateFPBinOp(FPBinOp Op, Value *LHS, Value *RHS, bool FastVariant = true);

  enum IntUnOp {
    reverse_bits,
    popcount,
  };

  Value *CreateIntUnOp(IntUnOp Op, Value *Operand);

  enum IntBinOp {
    max,
    min,
    mul_hi,
  };

  Value *CreateIntBinOp(IntBinOp Op, Value *LHS, Value *RHS, bool Signed = false);

  Value *CreateAtomicRMW(AtomicRMWInst::BinOp Op, Value *Ptr, Value *Val);

  // Metal's 64-bit atomic minimum or maximum, unsigned, which gives no old value: of a device word, and of a texel of
  // an RG32Uint texture (its low half the red). named and called as the Metal compiler does for atomic_ulong and for
  // textures of ulong in the AIR versions the converter writes (2.6 and 2.7; later ones take more arguments)
  void CreateAtomicMinMax64(bool Max, Value *Ptr, Value *Val);
  void CreateAtomicMinMax64(const Texture &Texture, Value *Handle, bool Max, Value *Pos, Value *ArrayIndex, Value *Val);

  llvm::Value *SanitizePosition(llvm::Value *Pos);

  /* Useful Helpers */

  ConstantFP *
  getFloat(float Value) {
    return ConstantFP::get(getContext(), APFloat{Value});
  }
  Constant *
  getFloat2(float Value1, float Value2) {
    return cast<Constant>(ConstantVector::get({getFloat(Value1), getFloat(Value2)}));
  }
  // Value *getFloat3(float Value1, float Value2, float Value3);
  // Value *getFloat4(float Value1, float Value2, float Value3, float Value4);

  ConstantFP *
  getHalf(uint16_t Value) {
    return ConstantFP::get(getContext(), APFloat{APFloat::IEEEhalf(), APInt{16, Value}});
  }

  ConstantInt *
  getInt(uint32_t Value) {
    return builder.getInt32(Value);
  }
  Constant *
  getInt2(uint32_t Value1, uint32_t Value2) {
    return cast<Constant>(ConstantVector::get({builder.getInt32(Value1), builder.getInt32(Value2)}));
  }
  Constant *
  getInt3(uint32_t Value1, uint32_t Value2, uint32_t Value3) {
    return cast<Constant>(
        ConstantVector::get({builder.getInt32(Value1), builder.getInt32(Value2), builder.getInt32(Value3)})
    );
  }
  Constant *
  getInt4(uint32_t Value1, uint32_t Value2, uint32_t Value3, uint32_t Value4) {
    return cast<Constant>(ConstantVector::get(
        {builder.getInt32(Value1), builder.getInt32(Value2), builder.getInt32(Value3), builder.getInt32(Value4)}
    ));
  }

  ConstantInt *
  getBool(bool Value) {
    return builder.getInt1(Value);
  };

  IRBuilderBase &builder;

  Module *
  getModule() const {
    assert(builder.GetInsertBlock()->getParent() && "");
    assert(builder.GetInsertBlock()->getParent()->getParent() && "");
    return builder.GetInsertBlock()->getParent()->getParent();
  }

  LLVMContext &
  getContext() const {
    return builder.getContext();
  };

  Type *
  getOrCreateStructType(const StringRef &Name) {
    StructType *Ty = StructType::getTypeByName(getContext(), Name);
    if (Ty)
      return Ty;
    return StructType::create(getContext(), Name);
  }

  Type *
  getIntTy() {
    return Type::getInt32Ty(getContext());
  };
  Type *
  getFloatTy() {
    return Type::getFloatTy(getContext());
  };
  Type *
  getHalfTy() {
    return Type::getHalfTy(getContext());
  };
  Type *
  getIntTy(uint32_t dim) {
    assert(dim > 0 && dim <= 4);
    if (dim == 1)
      return getIntTy();
    return FixedVectorType::get(getIntTy(), dim);
  };
  Type *
  getFloatTy(uint32_t dim) {
    assert(dim > 0 && dim <= 4);
    if (dim == 1)
      return getFloatTy();
    return FixedVectorType::get(getFloatTy(), dim);
  };
  Type *
  getHalfTy(uint32_t dim) {
    assert(dim > 0 && dim <= 4);
    if (dim == 1)
      return getHalfTy();
    return FixedVectorType::get(getHalfTy(), dim);
  };
  Type *
  getBoolTy() {
    return Type::getInt1Ty(getContext());
  };
  Type *
  getVoidTy() {
    return Type::getVoidTy(getContext());
  };
  Type *
  getByteTy() {
    return Type::getInt8Ty(getContext());
  };

  Type *getTextureHandleType(Texture::ResourceKind Kind);
  // the interpolant an interpolate_* call takes, typed (Metal does not take a plain pointer as one)
  Type *getInterpolantType() { return mullion::air::typed::Pointer(getOrCreateStructType("struct._interpolant_t"), 1); }
  Type *
  getTextureHandleType(const Texture &Texture) {
    return getTextureHandleType(Texture.kind);
  }
  Type *getTexelType(const Texture &Texture);
  Type *getTexelGatherType(const Texture &Texture);
  Type *getTextureSampleCoordType(const Texture &Texture);
  Type *getTextureRWPositionType(const Texture &Texture);
  static const TextureOperationInfo &getTextureInfo(Texture::ResourceKind Kind);

  Type *
  getTextureSampleResultType(const Texture &Texture) {
    return StructType::get(getContext(), {getTexelType(Texture), Type::getInt8Ty(getContext())});
  }

  Type *
  getTextureGatherResultType(const Texture &Texture) {
    return StructType::get(getContext(), {getTexelGatherType(Texture), Type::getInt8Ty(getContext())});
  }

  Type *
  getSamplerHandleType() {
    return mullion::air::typed::Pointer(getOrCreateStructType("struct._sampler_t"), 2);
  }
  Type *
  getMeshHandleType() {
    return mullion::air::typed::Pointer(getOrCreateStructType("struct._mesh_t"), 7);
  }
  Type *
  getMeshGridPropsType() {
    return mullion::air::typed::Pointer(getOrCreateStructType("struct._mesh_grid_properties_t"), 3);
  }

  Value *
  getMeshHandle() {
    Function *Fn = builder.GetInsertBlock()->getParent();
    if (Fn) {
      // the argument the function's typed signature has as this handle
      Type *MeshTy = getMeshHandleType();
      if (auto Signature = mullion::air::typed::Signature(Fn))
        for (auto &Arg : Fn->args())
          if (Signature->getParamType(Arg.getArgNo()) == MeshTy)
            return &Arg;
    }
    return nullptr;
  };

  Value *
  getMeshGridProps() {
    Function *Fn = builder.GetInsertBlock()->getParent();
    if (Fn) {
      // the argument the function's typed signature has as this handle
      Type *PropsTy = getMeshGridPropsType();
      if (auto Signature = mullion::air::typed::Signature(Fn))
        for (auto &Arg : Fn->args())
          if (Signature->getParamType(Arg.getArgNo()) == PropsTy)
            return &Arg;
    }
    return nullptr;
  };

  Value *
  getNaNToZero(Value *Operand) {
    return builder.CreateSelect(CreateIsNaN(Operand), Constant::getNullValue(Operand->getType()), Operand);
  };





  // a comparison takes a denormal reference as its sign's zero (D3D11.3 22.4.3); Metal compares it as it is
  Value *
  getDenormToZero(Value *Operand) {
    auto Bits = builder.CreateBitCast(Operand, getIntTy());
    auto &Context = getContext();
    auto Exponent = ConstantInt::get(Context, APFloat::getInf(APFloat::IEEEsingle()).bitcastToAPInt());
    auto Sign = builder.CreateAnd(Bits, ConstantInt::get(Context, APInt::getSignMask(32)));
    auto Flushed = builder.CreateICmpEQ(builder.CreateAnd(Bits, Exponent), getInt(0));
    return builder.CreateSelect(Flushed, builder.CreateBitCast(Sign, Operand->getType()), Operand);
  };

  std::string getTypeOverloadSuffix(Type *Ty, Signedness Sign = Signedness::DontCare, uint32_t PointerAddrSpace = ~0u);

  AttributeList
  AirAttributes(
      std::initializer_list<std::pair<unsigned, Attribute::AttrKind>> Kinds,
      MemoryEffects Memory = MemoryEffects::unknown()
  ) {
    auto &Context = getContext();
    SmallVector<std::pair<unsigned, Attribute>> Attrs;
    for (auto [Index, Kind] : Kinds) {
      auto Attr = Kind == Attribute::Captures ? Attribute::getWithCaptureInfo(Context, CaptureInfo::none())
                                             : Attribute::get(Context, Kind);
      Attrs.emplace_back(Index, Attr);
    }
    // in index order: the function's own (~0U) last
    if (Memory != MemoryEffects::unknown())
      Attrs.emplace_back(~0U, Attribute::getWithMemoryEffects(Context, Memory));
    Attrs.emplace_back(~0U, Attribute::get(Context, Attribute::NoUnwind));
    Attrs.emplace_back(~0U, Attribute::get(Context, Attribute::WillReturn));
    return AttributeList::get(Context, Attrs);
  }

  // the first arguments may be Metal handles whose types LLVM's opaque pointers no longer distinguish.
  CallInst *
  AirCall(
      StringRef Name, Type *Result, ArrayRef<Value *> Ops, AttributeList Attrs = {}, ArrayRef<Type *> Handles = {}
  ) {
    SmallVector<Type *> Tys(Handles);
    for (auto Op : Ops.drop_front(Handles.size()))
      Tys.push_back(Op->getType());
    auto Ty = FunctionType::get(Result, Tys, false);
    auto Fn = Handles.empty() ? getModule()->getOrInsertFunction(Name, Ty, Attrs)
                              : mullion::air::typed::GetOrInsertFunction(*getModule(), Name, Ty, Attrs);
    return builder.CreateCall(Fn, Ops);
  }

protected:
  raw_ostream &debug;
  SM50_SHADER_FLAG flags = {};

  // calls the AIR function `Name` of `Texture`, answering 0 where the texture stands for an unbound one
  Value *
  CreateTextureCall(const Texture &Texture, StringRef Name, Type *Result, ArrayRef<Value *> Ops, AttributeList Attrs);
  // `Cond ? Then() : Else()`, each in a block of its own, for texture calls whose types differ by the condition
  SmallVector<Value *, 2>
  Branch(Value *Cond, function_ref<SmallVector<Value *, 2>()> Then, function_ref<SmallVector<Value *, 2>()> Else);

  // whether the module is AIR 2.8 (Metal 4) or later, whose reads and texture atomics take more arguments
  bool IsAIR28();
  // a read's or a texture atomic's offset after its position and array index, 0, where the module's AIR takes one
  void PushTexelOffset(const Texture &Texture, SmallVectorImpl<Value *> &Ops);

  // a sample's coordinate or derivative, NaN read as 0 where the options ask for it
  Value *
  SampleCoord(Value *Coord) {
    return Has(SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO) ? getNaNToZero(Coord) : Coord;
  }

  Value *
  GetOffset(const Texture &Texture, const int32_t ImmOffset[3]) {
    switch (Texture.kind) {
    case Texture::texture1d:
    case Texture::texture1d_array:
      return TexelOffsets ? builder.CreateExtractElement(TexelOffsets, uint64_t(0)) : getInt(ImmOffset[0]);
    case Texture::texture2d:
    case Texture::texture2d_array:
    case Texture::depth2d:
    case Texture::depth2d_array:
      return TexelOffsets ? builder.CreateShuffleVector(TexelOffsets, ArrayRef<int>{0, 1})
                          : getInt2(ImmOffset[0], ImmOffset[1]);
    case Texture::texture3d:
      return TexelOffsets ? TexelOffsets : getInt3(ImmOffset[0], ImmOffset[1], ImmOffset[2]);
    default:
      break;
    }
    return nullptr;
  }

  std::pair<Value *, Value *>
  CreateSampleCommon(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, const int32_t Offset[3],
      bool ArgsControlBit, Value *Args1, Value *Args2
  ) {
    return CreateSampleCommon(
        Texture, Handle, Sampler, Coord, ArrayIndex, GetOffset(Texture, Offset), ArgsControlBit, Args1, Args2
    );
  }

  std::pair<Value *, Value *> CreateSampleCommon(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Offset,
      bool ArgsControlBit, Value *Args1, Value *Args2
  );

  std::pair<Value *, Value *>
  CreateSampleCmpCommon(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
      const int32_t Offset[3], bool ArgsControlBit, Value *Args1, Value *Args2
  ) {
    return CreateSampleCmpCommon(
        Texture, Handle, Sampler, Coord, ArrayIndex, Reference, GetOffset(Texture, Offset), ArgsControlBit, Args1, Args2
    );
  }

  std::pair<Value *, Value *> CreateSampleCmpCommon(
      const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
      Value *Offset, bool ArgsControlBit, Value *Args1, Value *Args2
  );

  Signedness
  getTexelSign(const Texture &Texture) {
    switch (Texture.sample_type) {
    case Texture::sample_int:
      return Signedness::Signed;
    case Texture::sample_uint:
      return Signedness::Unsigned;
    default:
      return Signedness::DontCare;
    }
  }
};

} // namespace llvm::air