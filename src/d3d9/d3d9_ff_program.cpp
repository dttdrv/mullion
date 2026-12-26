#include "d3d9_ff_program.hpp"
#include <algorithm>
#include <bit>
#include <optional>

namespace mullion::d3d9 {

namespace {

constexpr DWORD kX = 1, kY = 2, kZ = 4, kW = 8, kXYZ = 7, kXYZW = 15;

struct Register {
  DWORD token = 0;

  Register() = default;
  Register(UINT type, UINT index) :
      token(
          0x80000000u | ((type << D3DSP_REGTYPE_SHIFT) & D3DSP_REGTYPE_MASK) |
          ((type << D3DSP_REGTYPE_SHIFT2) & D3DSP_REGTYPE_MASK2) | index
      ) {}
};

struct Source {
  DWORD token;
  DWORD address = 0; // of a relative one, the token of the component it adds

  Source(Register reg) : token(reg.token | D3DSP_NOSWIZZLE) {}
  Source
  component(UINT at) const {
    Source one = *this;
    one.token = (token & ~DWORD(D3DSP_SWIZZLE_MASK)) | ((at * 0x55u) << D3DSP_SWIZZLE_SHIFT);
    return one;
  }
  Source
  x() const {
    return component(0);
  }
  Source
  y() const {
    return component(1);
  }
  Source
  z() const {
    return component(2);
  }
  Source
  w() const {
    return component(3);
  }
  Source
  swizzled(UINT x, UINT y, UINT z, UINT w) const {
    Source one = *this;
    one.token = (token & ~DWORD(D3DSP_SWIZZLE_MASK)) | ((x | y << 2 | z << 4 | w << 6) << D3DSP_SWIZZLE_SHIFT);
    return one;
  }
  Source
  modified(DWORD modifier) const {
    Source one = *this;
    one.token = (token & ~DWORD(D3DSP_SRCMOD_MASK)) | modifier;
    return one;
  }
  Source
  operator-() const {
    return modified(D3DSPSM_NEG);
  }
  Source
  relative_to(Source index) const {
    Source one = *this;
    one.token |= D3DSHADER_ADDRMODE_RELATIVE;
    one.address = index.token;
    return one;
  }
};

struct Dest {
  DWORD token;

  Dest(Register reg, DWORD mask = kXYZW) : token(reg.token | (mask << 16)) {}
  Dest
  saturated() const {
    Dest one = *this;
    one.token |= D3DSPDM_SATURATE;
    return one;
  }
};

class Program {
public:
  // `literals` is the register the constants 0, 0.5, 1 and 4 are in
  Program(DWORD version, UINT literals) : literals_(D3DSPR_CONST, literals), tokens_{version} {
    define(literals_, {0.0f, 0.5f, 1.0f, 4.0f});
  }

  void
  define(Register reg, const float (&values)[4]) {
    tokens_.insert(tokens_.end(), {D3DSIO_DEF | (5u << D3DSI_INSTLENGTH_SHIFT), Dest(reg).token});
    for (const float value : values)
      tokens_.push_back(std::bit_cast<DWORD>(value));
  }

  Source
  zero() const {
    return Source(literals_).x();
  }
  Source
  half() const {
    return Source(literals_).y();
  }
  Source
  one() const {
    return Source(literals_).z();
  }
  Source
  four() const {
    return Source(literals_).w();
  }
  Register
  temp() {
    return {D3DSPR_TEMP, temps_++};
  }

  void
  declare(DWORD usage, Register reg) {
    tokens_.insert(tokens_.end(), {D3DSIO_DCL | (2u << D3DSI_INSTLENGTH_SHIFT), 0x80000000u | usage, Dest(reg).token});
  }

  template <typename... Sources>
  void
  op(DWORD code, Dest dest, Sources... sources) {
    const size_t head = tokens_.size();
    tokens_.insert(tokens_.end(), {code, dest.token});
    for (const Source &source : {Source(sources)...}) {
      tokens_.push_back(source.token);
      if (source.address)
        tokens_.push_back(source.address);
    }
    tokens_[head] |= DWORD(tokens_.size() - head - 1) << D3DSI_INSTLENGTH_SHIFT;
  }
  void
  mov(Dest dest, Source value) {
    op(D3DSIO_MOV, dest, value);
  }

  // dest = vector * matrix, for the components the mask names, from the matrix's columns at `columns`, past `index` if
  // there is one
  void
  transform(
      Register dest, DWORD mask, Source vector, UINT columns, DWORD dot = D3DSIO_DP4,
      const std::optional<Source> &index = {}
  ) {
    for (UINT at = 0; at < 4; at++) {
      const Source column = constant(columns + at);
      if (mask & (1u << at))
        op(dot, Dest(dest, 1u << at), vector, index ? column.relative_to(*index) : column);
    }
  }

  static Register
  constant(UINT index) {
    return {D3DSPR_CONST, index};
  }

  std::vector<DWORD>
  end() {
    tokens_.push_back(D3DSIO_END);
    return std::move(tokens_);
  }

private:
  Register literals_;
  UINT temps_ = 0;
  std::vector<DWORD> tokens_;
};

using VR = FixedVertexRegister;
using Generated = FixedVertexKey::Generated;
using Blend = FixedVertexKey::Blend;

class VertexProgramWriter {
public:
  explicit VertexProgramWriter(const FixedVertexKey &key) : key_(key), p_(D3DVS_VERSION(2, 0), VR::kLiterals) {}

  std::vector<DWORD>
  write() {
    const Register position = input(key_.screen ? D3DDECLUSAGE_POSITIONT : D3DDECLUSAGE_POSITION, 0);
    if (key_.diffuse)
      diffuse_ = input(D3DDECLUSAGE_COLOR, 0);
    if (key_.specular)
      specular_ = input(D3DDECLUSAGE_COLOR, 1);
    if (key_.screen)
      p_.mov(kPosition, position);
    else
      place(position);
    if (key_.lighting.enabled) {
      light();
    } else {
      p_.mov(kDiffuse, diffuse_ ? Source(*diffuse_) : p_.one());
      p_.mov(kSpecular, specular_ ? Source(*specular_) : p_.zero());
    }
    fog();
    for (UINT stage = 0; stage < kFixedStages; stage++)
      if (key_.coordinates[stage].source != Generated::None)
        coordinate(key_.coordinates[stage], {D3DSPR_TEXCRDOUT, stage});
    return p_.end();
  }

private:
  inline static const Register kPosition{D3DSPR_RASTOUT, D3DSRO_POSITION}, kFog{D3DSPR_RASTOUT, D3DSRO_FOG};
  inline static const Register kDiffuse{D3DSPR_ATTROUT, 0}, kSpecular{D3DSPR_ATTROUT, 1};

  Register
  input(UINT usage, UINT index) {
    const Register reg{D3DSPR_INPUT, inputs_++};
    p_.declare(usage | (index << D3DSP_DCL_USAGEINDEX_SHIFT), reg);
    return reg;
  }

  // the position in clip space, and the position and the normal in eye space where something reads them
  void
  place(Register position) {
    Register object = p_.temp();
    p_.mov(Dest(object, kXYZ), position);
    if (key_.tween)
      p_.op(D3DSIO_LRP, Dest(object, kXYZ), Source(reg(VR::kTween)).x(), input(D3DDECLUSAGE_POSITION, 1), position);
    // the w of a D3DFVF_XYZW is not read (Wine visual.c test_ffp_w)
    p_.mov(Dest(object, kW), p_.one());

    std::optional<Register> object_normal;
    if (key_.normal) {
      object_normal = input(D3DDECLUSAGE_NORMAL, 0);
      if (key_.tween_normal) {
        const Register tweened = p_.temp();
        p_.op(D3DSIO_LRP, tweened, Source(reg(VR::kTween)).x(), input(D3DDECLUSAGE_NORMAL, 1), *object_normal);
        object_normal = tweened;
      }
    }

    if (key_.blend != Blend::None)
      blend(object, object_normal);
    p_.transform(kPosition, kXYZW, object, VR::kWorldViewProjection);
    if (key_.reads_eye()) {
      eye_ = p_.temp();
      p_.transform(eye_, kXYZ, object, VR::kWorldView);
    }
    if (key_.reads_normal()) {
      normal_ = p_.temp();
      if (object_normal)
        p_.transform(normal_, kXYZ, *object_normal, VR::kNormal, D3DSIO_DP3);
      else
        p_.mov(normal_, p_.zero());
      if (key_.normalize)
        p_.op(D3DSIO_NRM, Dest(normal_, kXYZ), normal_);
    }
  }

  // each weight belongs to a world matrix, and the last matrix takes what is left of one
  void
  blend(Register &object, std::optional<Register> &object_normal) {
    const Register placed = p_.temp(), turned = p_.temp(), rest = p_.temp(), one = p_.temp();
    std::optional<Register> weights;
    if (key_.weights)
      weights = input(D3DDECLUSAGE_BLENDWEIGHT, 0);
    const Register address{D3DSPR_ADDR, 0};
    if (key_.blend != Blend::Weights) {
      // a byte is read as its value, and a colour's as a fraction
      const bool colour = key_.blend == Blend::ColourIndices;
      const Register scale = reg(VR::kIndexScale), index = p_.temp();
      p_.define(scale, {VR::kPaletteRegisters * (colour ? 255.0f : 1.0f)});
      p_.op(D3DSIO_MUL, index, input(D3DDECLUSAGE_BLENDINDICES, 0), Source(scale).x());
      p_.op(D3DSIO_MOVA, address, colour ? Source(index).swizzled(2, 1, 0, 3) : Source(index));
    }
    p_.mov(rest, p_.one());
    p_.mov(placed, p_.zero());
    p_.mov(turned, p_.zero());
    for (UINT at = 0; at <= key_.weights; at++) {
      const bool last = at == key_.weights;
      const Source weight = last ? Source(rest).x() : Source(*weights).component(at);
      std::optional<Source> index;
      if (key_.blend != Blend::Weights)
        index = Source(address).component(at);
      const UINT matrix = VR::kPalette + (index ? 0 : at * VR::kPaletteRegisters);
      p_.transform(one, kXYZW, object, matrix, D3DSIO_DP4, index);
      p_.op(D3DSIO_MAD, placed, one, weight, placed);
      if (object_normal) {
        p_.transform(one, kXYZ, *object_normal, matrix + 4, D3DSIO_DP3, index);
        p_.op(D3DSIO_MAD, Dest(turned, kXYZ), one, weight, turned);
      }
      if (!last)
        p_.op(D3DSIO_ADD, rest, rest, -weight);
    }
    object = placed;
    if (object_normal)
      object_normal = turned;
  }

  Source
  material(uint8_t source, UINT constant) {
    if (source == D3DMCS_COLOR1)
      return *diffuse_;
    if (source == D3DMCS_COLOR2)
      return *specular_;
    return reg(constant);
  }

  // Microsoft Learn, "Mathematics of Lighting", in eye space
  void
  light() {
    const auto &lighting = key_.lighting;
    const Register ambient = p_.temp(), diffuse = p_.temp(), specular = p_.temp(), to_eye = p_.temp();
    p_.mov(ambient, reg(VR::kAmbient));
    p_.mov(diffuse, p_.zero());
    p_.mov(specular, p_.zero());
    if (lighting.specular) {
      if (lighting.local_viewer) {
        p_.op(D3DSIO_NRM, Dest(to_eye, kXYZ), -Source(eye_));
      } else {
        p_.mov(Dest(to_eye, kX | kY), p_.zero());
        p_.mov(Dest(to_eye, kZ), -p_.one());
      }
    }
    for (UINT at = 0; at < FixedVertexKey::kLights && lighting.lights[at]; at++) {
      const UINT base = VR::kLights + at * VR::kLightRegisters;
      const Source direction = reg(base + VR::kLightDirection), attenuation = reg(base + VR::kLightAttenuation);
      const Source cone = reg(base + VR::kLightCone), position = reg(base + VR::kLightPosition);
      // xyz points to the light, w is what reaches the vertex
      const Register reach = p_.temp(), work = p_.temp();
      if (lighting.lights[at] == D3DLIGHT_DIRECTIONAL) {
        p_.mov(Dest(reach, kXYZ), direction);
        p_.mov(Dest(reach, kW), p_.one());
      } else {
        p_.op(D3DSIO_ADD, Dest(reach, kXYZ), position, -Source(eye_));
        p_.op(D3DSIO_DP3, Dest(work, kX), reach, reach);
        p_.op(D3DSIO_RSQ, Dest(work, kY), Source(work).x());
        p_.op(D3DSIO_MUL, Dest(reach, kXYZ), reach, Source(work).y());
        // the distance and its square
        p_.op(D3DSIO_MUL, Dest(work, kY), Source(work).x(), Source(work).y());
        p_.op(D3DSIO_MAD, Dest(work, kZ), Source(work).y(), attenuation.y(), attenuation.x());
        p_.op(D3DSIO_MAD, Dest(work, kZ), Source(work).x(), attenuation.z(), Source(work).z());
        p_.op(D3DSIO_RCP, Dest(reach, kW), Source(work).z());
        p_.op(D3DSIO_SGE, Dest(work, kX), position.w(), Source(work).y());
        p_.op(D3DSIO_MUL, Dest(reach, kW), Source(reach).w(), Source(work).x());
        if (lighting.lights[at] == D3DLIGHT_SPOT) {
          p_.op(D3DSIO_DP3, Dest(work, kX), reach, direction);
          p_.op(D3DSIO_SLT, Dest(work, kZ), cone.x(), Source(work).x());
          p_.op(D3DSIO_ADD, Dest(work, kX), Source(work).x(), -cone.x());
          p_.op(D3DSIO_MUL, Dest(work, kX), Source(work).x(), cone.y());
          p_.op(D3DSIO_MIN, Dest(work, kX), Source(work).x(), p_.one());
          p_.op(D3DSIO_MAX, Dest(work, kX), Source(work).x(), p_.zero());
          p_.op(D3DSIO_POW, Dest(work, kX), Source(work).x(), cone.z());
          p_.op(D3DSIO_MUL, Dest(work, kX), Source(work).x(), Source(work).z());
          p_.op(D3DSIO_MUL, Dest(reach, kW), Source(reach).w(), Source(work).x());
        }
      }
      p_.op(D3DSIO_MAD, Dest(ambient, kXYZ), reg(base + VR::kLightAmbient), Source(reach).w(), ambient);
      p_.op(D3DSIO_DP3, Dest(work, kX), normal_, reach);
      p_.op(D3DSIO_MAX, Dest(work, kX), Source(work).x(), p_.zero());
      p_.op(D3DSIO_MUL, Dest(work, kY), Source(work).x(), Source(reach).w());
      p_.op(D3DSIO_MAD, Dest(diffuse, kXYZ), reg(base + VR::kLightDiffuse), Source(work).y(), diffuse);
      if (lighting.specular) {
        const Register halfway = p_.temp();
        p_.op(D3DSIO_ADD, Dest(halfway, kXYZ), reach, to_eye);
        p_.op(D3DSIO_NRM, Dest(halfway, kXYZ), halfway);
        p_.op(D3DSIO_DP3, Dest(work, kY), normal_, halfway);
        p_.op(D3DSIO_MAX, Dest(work, kY), Source(work).y(), p_.zero());
        p_.op(D3DSIO_POW, Dest(work, kY), Source(work).y(), Source(reg(VR::kPower)).x());
        // a face turned away from the light has no highlight
        p_.op(D3DSIO_SLT, Dest(work, kX), p_.zero(), Source(work).x());
        p_.op(D3DSIO_MUL, Dest(work, kY), Source(work).y(), Source(work).x());
        p_.op(D3DSIO_MUL, Dest(work, kY), Source(work).y(), Source(reach).w());
        p_.op(D3DSIO_MAD, Dest(specular, kXYZ), reg(base + VR::kLightSpecular), Source(work).y(), specular);
      }
    }
    const Source surface = material(lighting.diffuse_source, VR::kMaterialDiffuse);
    p_.op(D3DSIO_MUL, Dest(diffuse, kXYZ), diffuse, surface);
    p_.op(D3DSIO_MAD, Dest(diffuse, kXYZ), ambient, material(lighting.ambient_source, VR::kMaterialAmbient), diffuse);
    p_.op(D3DSIO_ADD, Dest(kDiffuse, kXYZ), diffuse, material(lighting.emissive_source, VR::kMaterialEmissive));
    p_.mov(Dest(kDiffuse, kW), surface);
    p_.op(D3DSIO_MUL, Dest(kSpecular, kXYZ), specular, material(lighting.specular_source, VR::kMaterialSpecular));
    p_.mov(Dest(kSpecular, kW), p_.zero());
  }

  void
  fog() {
    using Fog = FixedVertexKey::Fog;
    if (key_.fog == Fog::None)
      return;
    if (key_.fog == Fog::SpecularAlpha) {
      p_.mov(Dest(kFog, kX), Source(*specular_).w());
      return;
    }
    const Register distance = p_.temp();
    const Source d = Source(distance).x(), scale = Source(reg(VR::kFog)).x(), offset = Source(reg(VR::kFog)).y();
    if (key_.range_fog) {
      p_.op(D3DSIO_DP3, Dest(distance, kY), eye_, eye_);
      p_.op(D3DSIO_RSQ, Dest(distance, kX), Source(distance).y());
      p_.op(D3DSIO_MUL, Dest(distance, kX), d, Source(distance).y());
    } else {
      p_.mov(Dest(distance, kX), Source(eye_).z().modified(D3DSPSM_ABS));
    }
    if (key_.fog == Fog::Linear) {
      p_.op(D3DSIO_MAD, Dest(kFog, kX), d, scale, offset);
      return;
    }
    p_.op(D3DSIO_MUL, Dest(distance, kX), d, scale);
    if (key_.fog == Fog::Exp2)
      p_.op(D3DSIO_MUL, Dest(distance, kX), d, d);
    p_.op(D3DSIO_EXP, Dest(kFog, kX), -d);
  }

  void
  coordinate(const FixedVertexKey::Coordinate &from, Register out) {
    if (from.source == Generated::Attribute && key_.screen) {
      const Register value = input(D3DDECLUSAGE_TEXCOORD, from.set);
      p_.mov(out, value);
      if (from.projected)
        p_.mov(Dest(out, kW), Source(value).component(from.count - 1));
      return;
    }
    const Register value = p_.temp();
    UINT width = 3;
    p_.mov(value, p_.zero());
    switch (from.source) {
    case Generated::Attribute:
      width = from.width;
      p_.mov(Dest(value, (1u << width) - 1), input(D3DDECLUSAGE_TEXCOORD, from.set));
      break;
    case Generated::Normal:
      p_.mov(Dest(value, kXYZ), normal_);
      break;
    case Generated::Position:
      p_.mov(Dest(value, kXYZ), eye_);
      break;
    default: {
      // the view reflected by the normal: v - 2 (v . n) n
      const Register view = p_.temp(), twice = p_.temp();
      p_.op(D3DSIO_NRM, Dest(view, kXYZ), eye_);
      p_.op(D3DSIO_DP3, Dest(twice, kX), view, normal_);
      p_.op(D3DSIO_ADD, Dest(twice, kX), Source(twice).x(), Source(twice).x());
      p_.op(D3DSIO_MAD, Dest(value, kXYZ), normal_, -Source(twice).x(), view);
      if (from.source == Generated::SphereMap) {
        // xy / (2 |r - (0, 0, 1)|) + 0.5
        width = 4;
        p_.op(D3DSIO_ADD, Dest(value, kZ), Source(value).z(), -p_.one());
        p_.op(D3DSIO_DP3, Dest(twice, kX), value, value);
        p_.op(D3DSIO_RSQ, Dest(twice, kX), Source(twice).x());
        p_.op(D3DSIO_MUL, Dest(twice, kX), Source(twice).x(), p_.half());
        p_.op(D3DSIO_MAD, Dest(value, kX | kY), value, Source(twice).x(), p_.half());
        p_.mov(Dest(value, kZ), p_.zero());
        p_.mov(Dest(value, kW), p_.one());
      }
      break;
    }
    }
    if (from.count) {
      // the matrix reads a one after the components the coordinate has
      if (width < 4)
        p_.mov(Dest(value, 1u << width), p_.one());
      const Register moved = p_.temp();
      p_.mov(moved, p_.zero());
      const UINT stage = out.token & D3DSP_REGNUM_MASK;
      p_.transform(moved, (1u << from.count) - 1, value, VR::kTexture + stage * 4);
      width = from.count;
      if (from.projected && width < 4)
        p_.mov(Dest(moved, kW), Source(moved).component(width - 1));
      p_.mov(out, moved);
      return;
    }
    // a projected stage divides by the last component the coordinate has
    if (from.projected && width < 4)
      p_.mov(Dest(value, kW), Source(value).component(width - 1));
    p_.mov(out, value);
  }

  static Register
  reg(UINT index) {
    return Program::constant(index);
  }

  const FixedVertexKey &key_;
  Program p_;
  UINT inputs_ = 0;
  std::optional<Register> diffuse_, specular_;
  Register eye_, normal_;
};

using PR = FixedPixelRegister;

class PixelProgramWriter {
public:
  explicit PixelProgramWriter(const FixedPixelKey &key) : key_(key), p_(D3DPS_VERSION(2, 0), 31) {}

  std::vector<DWORD>
  write() {
    p_.mov(current_, diffuse_);
    p_.mov(temp_, p_.zero());
    for (UINT at = 0; at < kFixedStages && key_.stages[at].colour_op; at++)
      stage(at);
    if (key_.specular)
      p_.op(D3DSIO_ADD, Dest(current_, kXYZ), current_, specular_);
    p_.mov(Register{D3DSPR_COLOROUT, 0}, current_);
    return p_.end();
  }

private:
  static bool
  bumps(DWORD op) {
    return op == D3DTOP_BUMPENVMAP || op == D3DTOP_BUMPENVMAPLUMINANCE;
  }

  void
  sample(UINT at) {
    sample_texel(at);
    if (key_.stages[at].two_channels)
      p_.mov(Dest(texel_, kZ | kW), p_.one());
  }

  void
  sample_texel(UINT at) {
    const auto &stage = key_.stages[at];
    const Register coordinate{D3DSPR_TEXTURE, at}, sampler{D3DSPR_SAMPLER, at};
    p_.declare(0, coordinate);
    p_.declare(
        stage.texture == FixedPixelKey::Texture::Cube     ? D3DSTT_CUBE
        : stage.texture == FixedPixelKey::Texture::Volume ? D3DSTT_VOLUME
                                                          : D3DSTT_2D,
        sampler
    );
    const DWORD bump = at ? key_.stages[at - 1].colour_op : D3DTOP_DISABLE;
    if (!bumps(bump)) {
      p_.op(D3DSIO_TEX | (stage.projected ? D3DSI_TEXLD_PROJECT : 0u), texel_, coordinate, sampler);
      return;
    }
    // the stage before left its texel, whose red and green are the offset
    const Register moved = p_.temp(), offset = p_.temp();
    p_.mov(moved, coordinate);
    if (stage.projected) {
      p_.op(D3DSIO_RCP, Dest(moved, kW), Source(moved).w());
      p_.op(D3DSIO_MUL, Dest(moved, kXYZ), moved, Source(moved).w());
    }
    const Source matrix = Program::constant(PR::kBump + at - 1), texel = texel_;
    p_.op(D3DSIO_MUL, Dest(offset, kX), texel.x(), matrix.x());
    p_.op(D3DSIO_MAD, Dest(offset, kX), texel.y(), matrix.z(), Source(offset).x());
    p_.op(D3DSIO_MUL, Dest(offset, kY), texel.x(), matrix.y());
    p_.op(D3DSIO_MAD, Dest(offset, kY), texel.y(), matrix.w(), Source(offset).y());
    p_.op(D3DSIO_ADD, Dest(moved, kX | kY), moved, offset);
    const Register luminance = p_.temp();
    if (bump == D3DTOP_BUMPENVMAPLUMINANCE) {
      const Source range = Program::constant(PR::kLuminance + at - 1);
      p_.op(D3DSIO_MAD, Dest(luminance, kX).saturated(), texel.z(), range.x(), range.y());
    }
    p_.op(D3DSIO_TEX, texel_, moved, sampler);
    if (bump == D3DTOP_BUMPENVMAPLUMINANCE)
      p_.op(D3DSIO_MUL, Dest(texel_, kXYZ), texel, Source(luminance).x());
  }

  void
  stage(UINT at) {
    const auto &stage = key_.stages[at];
    if (stage.texture != FixedPixelKey::Texture::None)
      sample(at);
    // a bump stage only moves the next one's coordinate
    if (bumps(stage.colour_op))
      return;
    const Register result = p_.temp();
    // a dot product goes to all four components, whatever the alpha operation is
    const bool dot = stage.colour_op == D3DTOP_DOTPRODUCT3;
    const auto premodulated = [&](uint8_t FixedPixelKey::Stage::*op) {
      return at && key_.stages[at - 1].*op == D3DTOP_PREMODULATE;
    };
    combine(at, stage.colour_op, stage.colour_args, dot ? kXYZW : kXYZ, result,
            premodulated(&FixedPixelKey::Stage::colour_op));
    if (!dot && stage.alpha_op == D3DTOP_DISABLE)
      p_.mov(Dest(result, kW), current_);
    else if (!dot)
      combine(at, stage.alpha_op, stage.alpha_args, kW, result, premodulated(&FixedPixelKey::Stage::alpha_op));
    p_.mov(stage.to_temp ? temp_ : current_, result);
  }

  Source
  argument(UINT stage, DWORD arg, bool premodulated) {
    Source value = current_;
    switch (arg & D3DTA_SELECTMASK) {
    case D3DTA_DIFFUSE:
      value = diffuse_;
      break;
    case D3DTA_TEXTURE:
      value = texel_;
      break;
    case D3DTA_TFACTOR:
      value = Program::constant(PR::kFactor);
      break;
    case D3DTA_SPECULAR:
      value = specular_;
      break;
    case D3DTA_TEMP:
      value = temp_;
      break;
    case D3DTA_CONSTANT:
      value = Program::constant(PR::kStage + stage);
      break;
    default: // D3DTA_CURRENT
      if (premodulated) {
        const Register product = p_.temp();
        p_.op(D3DSIO_MUL, product, current_, texel_);
        value = product;
      }
      break;
    }
    if (arg & D3DTA_ALPHAREPLICATE)
      value = value.w();
    if (arg & D3DTA_COMPLEMENT) {
      const Register inverse = p_.temp();
      p_.op(D3DSIO_ADD, inverse, p_.one(), -value);
      value = inverse;
    }
    return value;
  }

  // Microsoft Learn, D3DTEXTUREOP. after a D3DTOP_PREMODULATE, the current colour is read times this stage's texel
  void
  combine(UINT stage, DWORD op, const uint8_t (&args)[3], DWORD mask, Register result, bool premodulated) {
    const UINT read = texture_op_arguments(op);
    const auto arg = [&](UINT which) {
      return read & (1u << which) ? argument(stage, args[which], premodulated) : p_.zero();
    };
    const Source a0 = arg(0), a1 = arg(1), a2 = arg(2);
    const Dest out = Dest(result, mask).saturated();
    const Register work = p_.temp();
    const Source alpha = op == D3DTOP_BLENDDIFFUSEALPHA   ? Source(diffuse_).w()
                         : op == D3DTOP_BLENDFACTORALPHA  ? Source(Program::constant(PR::kFactor)).w()
                         : op == D3DTOP_BLENDCURRENTALPHA ? Source(current_).w()
                                                          : Source(texel_).w();
    switch (op) {
    case D3DTOP_SELECTARG1:
    case D3DTOP_PREMODULATE:
      p_.mov(out, a1);
      break;
    case D3DTOP_SELECTARG2:
      p_.mov(out, a2);
      break;
    case D3DTOP_MODULATE:
      p_.op(D3DSIO_MUL, out, a1, a2);
      break;
    case D3DTOP_MODULATE2X:
      p_.op(D3DSIO_MUL, work, a1, a2);
      p_.op(D3DSIO_ADD, out, work, work);
      break;
    case D3DTOP_MODULATE4X:
      p_.op(D3DSIO_MUL, work, a1, a2);
      p_.op(D3DSIO_MUL, out, work, p_.four());
      break;
    case D3DTOP_ADD:
      p_.op(D3DSIO_ADD, out, a1, a2);
      break;
    case D3DTOP_ADDSIGNED:
      p_.op(D3DSIO_ADD, work, a1, a2);
      p_.op(D3DSIO_ADD, out, work, -p_.half());
      break;
    case D3DTOP_ADDSIGNED2X:
      p_.op(D3DSIO_ADD, work, a1, a2);
      p_.op(D3DSIO_ADD, work, work, -p_.half());
      p_.op(D3DSIO_ADD, out, work, work);
      break;
    case D3DTOP_SUBTRACT:
      p_.op(D3DSIO_ADD, out, a1, -a2);
      break;
    case D3DTOP_ADDSMOOTH:
      p_.op(D3DSIO_ADD, work, p_.one(), -a1);
      p_.op(D3DSIO_MAD, out, work, a2, a1);
      break;
    case D3DTOP_BLENDDIFFUSEALPHA:
    case D3DTOP_BLENDTEXTUREALPHA:
    case D3DTOP_BLENDFACTORALPHA:
    case D3DTOP_BLENDCURRENTALPHA:
      p_.op(D3DSIO_LRP, out, alpha, a1, a2);
      break;
    case D3DTOP_BLENDTEXTUREALPHAPM:
      p_.op(D3DSIO_ADD, work, p_.one(), -alpha);
      p_.op(D3DSIO_MAD, out, a2, work, a1);
      break;
    case D3DTOP_MODULATEALPHA_ADDCOLOR:
      p_.op(D3DSIO_MAD, out, a1.w(), a2, a1);
      break;
    case D3DTOP_MODULATECOLOR_ADDALPHA:
      p_.op(D3DSIO_MAD, out, a1, a2, a1.w());
      break;
    case D3DTOP_MODULATEINVALPHA_ADDCOLOR:
      p_.op(D3DSIO_ADD, work, p_.one(), -a1.w());
      p_.op(D3DSIO_MAD, out, work, a2, a1);
      break;
    case D3DTOP_MODULATEINVCOLOR_ADDALPHA:
      p_.op(D3DSIO_ADD, work, p_.one(), -a1);
      p_.op(D3DSIO_MAD, out, work, a2, a1.w());
      break;
    case D3DTOP_DOTPRODUCT3: {
      const Register other = p_.temp();
      p_.op(D3DSIO_ADD, work, a1, -p_.half());
      p_.op(D3DSIO_ADD, other, a2, -p_.half());
      p_.op(D3DSIO_DP3, work, work, other);
      p_.op(D3DSIO_MUL, out, work, p_.four());
      break;
    }
    case D3DTOP_MULTIPLYADD:
      p_.op(D3DSIO_MAD, out, a1, a2, a0);
      break;
    case D3DTOP_LERP:
      p_.op(D3DSIO_LRP, out, a0, a1, a2);
      break;
    default: // the bump operations, which only a colour has
      p_.mov(out, current_);
      break;
    }
  }

  const FixedPixelKey &key_;
  Program p_;
  const Register diffuse_{D3DSPR_INPUT, 0}, specular_{D3DSPR_INPUT, 1};
  const Register current_ = p_.temp(), temp_ = p_.temp(), texel_ = p_.temp();
};

} // namespace

bool
FixedVertexKey::reads_eye() const {
  const auto from_position = [](const Coordinate &coordinate) {
    return coordinate.source == Generated::Position || coordinate.source == Generated::Reflection ||
           coordinate.source == Generated::SphereMap;
  };
  const auto placed = [](uint8_t light) { return light == D3DLIGHT_POINT || light == D3DLIGHT_SPOT; };
  return fog >= Fog::Linear || lighting.local_viewer ||
         std::ranges::any_of(lighting.lights, placed) || std::ranges::any_of(coordinates, from_position);
}

bool
FixedVertexKey::reads_normal() const {
  const auto from_normal = [](const Coordinate &coordinate) {
    return coordinate.source == Generated::Normal || coordinate.source == Generated::Reflection ||
           coordinate.source == Generated::SphereMap;
  };
  return lighting.lights[0] || std::ranges::any_of(coordinates, from_normal);
}

Stale
fixed_vertex_reads(D3DRENDERSTATETYPE state) {
  switch (state) {
  case D3DRS_LIGHTING:
  case D3DRS_SPECULARENABLE:
  case D3DRS_LOCALVIEWER:
  case D3DRS_NORMALIZENORMALS:
  case D3DRS_COLORVERTEX:
  case D3DRS_DIFFUSEMATERIALSOURCE:
  case D3DRS_AMBIENTMATERIALSOURCE:
  case D3DRS_EMISSIVEMATERIALSOURCE:
  case D3DRS_SPECULARMATERIALSOURCE:
  case D3DRS_FOGENABLE:
  case D3DRS_FOGTABLEMODE:
  case D3DRS_FOGVERTEXMODE:
  case D3DRS_RANGEFOGENABLE:
  case D3DRS_VERTEXBLEND:
  case D3DRS_INDEXEDVERTEXBLENDENABLE:
    return Stale::Program;
  case D3DRS_AMBIENT:
  case D3DRS_FOGSTART:
  case D3DRS_FOGEND:
  case D3DRS_FOGDENSITY:
    return Stale::Constants;
  case D3DRS_TWEENFACTOR:
    return Stale::Matrices;
  default:
    return Stale::No;
  }
}

Stale
fixed_pixel_reads(D3DRENDERSTATETYPE state) {
  return state == D3DRS_SPECULARENABLE   ? Stale::Program
         : state == D3DRS_TEXTUREFACTOR ? Stale::Constants
                                         : Stale::No;
}

Stale
fixed_vertex_reads(D3DTEXTURESTAGESTATETYPE state) {
  return state == D3DTSS_TEXCOORDINDEX || state == D3DTSS_TEXTURETRANSFORMFLAGS ? Stale::Program : Stale::No;
}

Stale
fixed_pixel_reads(D3DTEXTURESTAGESTATETYPE state) {
  switch (state) {
  case D3DTSS_TEXCOORDINDEX:
    return Stale::No;
  case D3DTSS_CONSTANT:
  case D3DTSS_BUMPENVMAT00:
  case D3DTSS_BUMPENVMAT01:
  case D3DTSS_BUMPENVMAT10:
  case D3DTSS_BUMPENVMAT11:
  case D3DTSS_BUMPENVLSCALE:
  case D3DTSS_BUMPENVLOFFSET:
    return Stale::Constants;
  default:
    return Stale::Program;
  }
}

UINT
texture_op_arguments(DWORD op) {
  switch (op) {
  case D3DTOP_DISABLE:
  case D3DTOP_BUMPENVMAP:
  case D3DTOP_BUMPENVMAPLUMINANCE:
    return 0;
  case D3DTOP_SELECTARG1:
  case D3DTOP_PREMODULATE:
    return 1u << 1;
  case D3DTOP_SELECTARG2:
    return 1u << 2;
  case D3DTOP_MULTIPLYADD:
  case D3DTOP_LERP:
    return 7;
  default:
    return 1u << 1 | 1u << 2;
  }
}

std::vector<DWORD>
fixed_vertex_program(const FixedVertexKey &key) {
  return VertexProgramWriter(key).write();
}

std::vector<DWORD>
fixed_pixel_program(const FixedPixelKey &key) {
  return PixelProgramWriter(key).write();
}

} // namespace mullion::d3d9
