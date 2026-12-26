// the vertex and pixel programs a draw with no shader of its own runs. Direct3D 9's fixed function is state, so each
// combination a draw uses is written as the vs_2_0 or ps_2_0 a game could have made, and takes the path a game's own
// programs take from there (d3d9_shader_translator.cpp). what the state only gives a value to is a constant, so a light
// that moves or a factor that changes keeps the program.
#pragma once
#include "d3d9_common.hpp"
#include <functional>
#include <string_view>
#include <type_traits>
#include <vector>

namespace mullion::d3d9 {

inline constexpr UINT kFixedStages = 8;

// what the vertices of a declaration bring to the fixed function
struct FixedInputs {
  enum class Position : uint8_t { None, Object, Screen };
  Position position = Position::None;
  bool second_position = false;
  bool normal = false;
  bool second_normal = false;
  bool diffuse = false;
  bool specular = false;
  uint8_t weights = 0;
  // a colour has the same four bytes, which a shader reads as red, green and blue from the third down
  enum class Indices : uint8_t { None, Bytes, Colour };
  Indices indices = Indices::None;
  // the components of each texture coordinate set, 0 for one the declaration leaves out
  uint8_t coordinates[kFixedStages] = {};
  // what a vertex of stream 0 takes
  UINT stride = 0;

  bool operator==(const FixedInputs &) const = default;
};

// what a change of state leaves out of date in a program of the fixed function's, each with those before it: the
// matrices, the rest of its constants, or which program it is
enum class Stale : uint8_t { No, Matrices, Constants, Program };

// a program's key is hashed by its bytes
template <typename Key> struct FixedKeyHash {
  static_assert(std::has_unique_object_representations_v<Key>);
  size_t
  operator()(const Key &key) const {
    return std::hash<std::string_view>{}({reinterpret_cast<const char *>(&key), sizeof(key)});
  }
};

struct FixedVertexKey {
  // which world matrices place a vertex: the state's one, the first of the palette by weight, or those the vertex names
  enum class Blend : uint8_t { None, Weights, ByteIndices, ColourIndices };
  enum class Fog : uint8_t { None, SpecularAlpha, Linear, Exp, Exp2 };
  enum class Generated : uint8_t { None, Attribute, Normal, Position, Reflection, SphereMap };
  static constexpr UINT kLights = 8;
  struct Coordinate {
    Generated source = Generated::None;
    uint8_t set = 0;   // of an Attribute
    uint8_t width = 0; // of an Attribute
    // what the stage's matrix leaves, 2 to 4, and 0 without one. in screen space, the component a projected stage
    // divides by, from 1
    uint8_t count = 0;
    bool projected = false;

    bool operator==(const Coordinate &) const = default;
  };
  struct Lighting {
    bool enabled = false;
    bool specular = false;
    bool local_viewer = false;
    // the D3DMATERIALCOLORSOURCE of each reflectance
    uint8_t diffuse_source = 0, ambient_source = 0, emissive_source = 0, specular_source = 0;
    // the D3DLIGHTTYPE of each enabled light, 0 past the last
    uint8_t lights[kLights] = {};

    bool operator==(const Lighting &) const = default;
  };

  bool screen = false; // D3DFVF_XYZRHW
  bool tween = false;
  bool normal = false;
  bool tween_normal = false;
  bool normalize = false;
  bool diffuse = false;
  bool specular = false;
  Blend blend = Blend::None;
  uint8_t weights = 0;
  Fog fog = Fog::None;
  bool range_fog = false;
  Lighting lighting;
  Coordinate coordinates[kFixedStages];

  bool operator==(const FixedVertexKey &) const = default;

  // whether anything is worked out from the vertex's position or its normal in eye space
  bool reads_eye() const;
  bool reads_normal() const;
};

// where the vertex program reads its constants. a matrix is kept by columns, so each component is one dp4
struct FixedVertexRegister {
  static constexpr UINT kWorldViewProjection = 0;
  static constexpr UINT kFog = 4;   // x and y scale and offset the distance
  static constexpr UINT kTween = 5; // x
  static constexpr UINT kWorldView = 6;
  static constexpr UINT kNormal = 10; // three registers
  static constexpr UINT kAmbient = 13, kMaterialDiffuse = 14, kMaterialAmbient = 15, kMaterialEmissive = 16;
  static constexpr UINT kMaterialSpecular = 17, kPower = 18;
  static constexpr UINT kLights = 19;
  // of each light: its position and range, the direction to it, its attenuation, a spot's cone and the three colours
  static constexpr UINT kLightPosition = 0, kLightDirection = 1, kLightAttenuation = 2, kLightCone = 3;
  static constexpr UINT kLightDiffuse = 4, kLightAmbient = 5, kLightSpecular = 6, kLightRegisters = 7;
  static constexpr UINT kTexture = kLights + FixedVertexKey::kLights * kLightRegisters;
  // the literals of the program are the last two registers, and the world matrices a vertex is blended by, each with
  // its normal matrix, take what is left. the matrices above then have no world in them
  static constexpr UINT kLiterals = 255, kIndexScale = 254;
  static constexpr UINT kPalette = kTexture + kFixedStages * 4, kPaletteRegisters = 7;
  static constexpr UINT kPaletteMatrices = (kIndexScale - kPalette) / kPaletteRegisters;
};

struct FixedPixelKey {
  enum class Texture : uint8_t { None, Flat, Cube, Volume };
  struct Stage {
    uint8_t colour_op = 0, alpha_op = 0;
    uint8_t colour_args[3] = {}, alpha_args[3] = {};
    bool to_temp = false;
    Texture texture = Texture::None;
    bool projected = false;
    bool two_channels = false; // the texture has no blue or alpha, which read as one

    bool operator==(const Stage &) const = default;
  };
  // up to the first stage that is off
  Stage stages[kFixedStages];
  bool specular = false;

  bool operator==(const FixedPixelKey &) const = default;
};

struct FixedPixelRegister {
  static constexpr UINT kFactor = 0;
  static constexpr UINT kStage = 1;      // each stage's D3DTSS_CONSTANT
  static constexpr UINT kBump = 9;       // each stage's bump matrix
  static constexpr UINT kLuminance = 17; // each stage's luminance scale and offset
};

// what a render state or a texture stage state means to each program
Stale fixed_vertex_reads(D3DRENDERSTATETYPE state);
Stale fixed_pixel_reads(D3DRENDERSTATETYPE state);
Stale fixed_vertex_reads(D3DTEXTURESTAGESTATETYPE state);
Stale fixed_pixel_reads(D3DTEXTURESTAGESTATETYPE state);

// the arguments an operation reads, a bit each from argument 0 up
UINT texture_op_arguments(DWORD op);

std::vector<DWORD> fixed_vertex_program(const FixedVertexKey &key);
std::vector<DWORD> fixed_pixel_program(const FixedPixelKey &key);

} // namespace mullion::d3d9
