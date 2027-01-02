#include "stddef.h"
#include "stdint.h"
#include "stdbool.h"
#include "airconv_sparse.h"

#ifndef __AIRCONV_H
#define __AIRCONV_H

#define AIRCONV_VERSION 287

#ifdef __cplusplus
#include <string>

enum class SM50BindingType : uint32_t {
  ConstantBuffer,
  Sampler,
  SRV,
  UAV,
};
#else
typedef uint32_t SM50BindingType;
#endif

enum SM50_BINDING_INDEX: uint32_t {
  SM50_BINDING_INDEX_CONSTANT_BUFFER = 0,
  SM50_BINDING_INDEX_ARGUMENT_TABLE = 1,
  SM50_BINDING_INDEX_VERTEX_BUFFER = 2,
  SM50_BINDING_INDEX_INDEX_BUFFER = 3,
  SM50_BINDING_INDEX_DRAW_ARGUMENTS = 4,
  SM50_BINDING_INDEX_INDIRECT_ARGUMENTS = 4,
  /* the threadgroups along x, y and z (three uints) of the dispatch a SM50_SHADER_FLAG_RESIDENT_GROUPS kernel runs */
  SM50_BINDING_INDEX_DISPATCH_GROUPS = 4,
  SM50_BINDING_INDEX_STREAM_OUTPUT0 = 5,
  /* For multiple stages in the same shader function */
  SM50_BINDING_INDEX_CONSTANT_BUFFER2 = 6,
  SM50_BINDING_INDEX_ARGUMENT_TABLE2 = 7,
  /* the draw's control points per patch, for a hull shader that declares none (SM50_INDEX_BUFFER_FORMAT_VIEW only) */
  SM50_BINDING_INDEX_PATCH_SIZE = 8,
  /* the grid origin, uint2 for geometry or uint3 for tessellation, in dispatch order */
  SM50_BINDING_INDEX_DRAW_ORIGIN = 9,
  SM50_BINDING_INDEX_PIPELINE_STATISTICS = SM50_BINDING_INDEX_DRAW_ORIGIN + 1,
  /* each of the SM50_VIEWPORTS viewports' MinDepth and MaxDepth (float2), for a pixel shader that writes depth, then
     at SM50_SAMPLE_PATTERN,
     SetSamplePositions' sample count (uint) and its positions (uint4), a byte each, x in the low four bits and y in
     the high, for one that finds the forced samples covered itself (forced_samples) */
  SM50_BINDING_INDEX_DEPTH_RANGES = SM50_BINDING_INDEX_PIPELINE_STATISTICS + 1,
  /* what the stage before the rasterizer multiplies a position's x and y by (float), the inverse of the factor
     Metal's viewports are larger by than the application's; then the width and height of each of the
     SM50_VIEWPORTS viewports, as the application gave them; then, at SM50_RASTER_SCALE_MESH_ORIGIN, the first group
     (uint3) of a D3D12 mesh shader without an amplification shader, not zero where DispatchMesh runs in parts */
  SM50_BINDING_INDEX_RASTER_SCALE = SM50_BINDING_INDEX_DEPTH_RANGES + 1,
  /* after the vertex stage's scale because Metal 4 shares the table with the fragment stage.
     the depth bounds test of a GPU without one, a pixel shader's (SM50_SHADER_PSO_PIXEL_SHADER_DATA's depth_bounds):
     whether the draw has it and the row pitch of the samples that pass it, two uints, then those samples, a byte for
     each pixel */
  SM50_BINDING_INDEX_DEPTH_BOUNDS = SM50_BINDING_INDEX_RASTER_SCALE + 1,
  SM50_BINDING_INDEX_DEPTH_BOUNDS_SAMPLES = SM50_BINDING_INDEX_DEPTH_BOUNDS + 1,
  /* a conservative rasterizer's mesh stage: the viewports, SM50_CONSERVATIVE_VIEWPORTS */
  SM50_BINDING_INDEX_VIEWPORTS = SM50_BINDING_INDEX_PIPELINE_STATISTICS + 1,
  /* variable rate shading, a pixel shader's (SM50_SHADER_PSO_PIXEL_SHADER_DATA's coarse_shading): the rates and
     combiners (SM50_SHADING_RATE), then the shading rate image's bytes, a D3D12_SHADING_RATE for each tile */
  SM50_BINDING_INDEX_SHADING_RATE = SM50_BINDING_INDEX_DEPTH_BOUNDS_SAMPLES + 1,
  SM50_BINDING_INDEX_SHADING_RATE_IMAGE = SM50_BINDING_INDEX_SHADING_RATE + 1,
  /* a tessellation pipeline's object and mesh stages: the device's tessellation templates (air_tessellation.metal's
     tess_template), which every tessellated draw binds */
  SM50_BINDING_INDEX_TESSELLATION_TEMPLATES = SM50_BINDING_INDEX_SHADING_RATE_IMAGE + 1,
  /* a view instanced pipeline's every stage (SM50_SHADER_FLAG_VIEW_INSTANCING): the draw's view, SM50_VIEW_INSTANCE */
  SM50_BINDING_INDEX_VIEW_INSTANCE = SM50_BINDING_INDEX_TESSELLATION_TEMPLATES + 1,

  SM50_BINDING_INDEX_ROOT_ARGUMENTS = 0,
  SM50_BINDING_INDEX_STATIC_SAMPLERS = 1,
};

/* the viewports a primitive may choose from (D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) */
#define SM50_VIEWPORTS 16
#define SM50_SAMPLE_PATTERN (2 * SM50_VIEWPORTS)
#define SM50_SAMPLE_PATTERN_WORDS 5
/* the word of SM50_BINDING_INDEX_RASTER_SCALE's buffer where scale_y, bias_x, bias_y start, then the mesh group origin */
#define SM50_RASTER_SCALE_TRANSFORM (1 + 2 * SM50_VIEWPORTS)
#define SM50_RASTER_SCALE_MESH_ORIGIN (SM50_RASTER_SCALE_TRANSFORM + 3)
#define SM50_RASTER_SCALE_WORDS (SM50_RASTER_SCALE_MESH_ORIGIN + 3)

/* the bytes before the lock table of 64-bit atomics, which every root signature's arguments name, are the header of
 * an acceleration structure of nothing: what a null structure is to a ray query */
#define SM50_NULL_ACCELERATION_STRUCTURE_HEADER_SIZE 16

enum MTL_SM50_SHADER_ARGUMENT_FLAG : uint32_t {
  MTL_SM50_SHADER_ARGUMENT_BUFFER = 1 << 0,
  MTL_SM50_SHADER_ARGUMENT_TEXTURE = 1 << 1,
  MTL_SM50_SHADER_ARGUMENT_ELEMENT_WIDTH = 1 << 2,
  MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER = 1 << 3,
  MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP = 1 << 4,
  MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET = 1 << 5,
  MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY = 1 << 6,
  MTL_SM50_SHADER_ARGUMENT_TEXTURE_MULTISAMPLE = 1 << 7,
  MTL_SM50_SHADER_ARGUMENT_READ_ACCESS = 1 << 10,
  MTL_SM50_SHADER_ARGUMENT_WRITE_ACCESS = 1 << 11,
  // a UAV is loaded from (READ_ACCESS counts an atomic too) and is not rasterizer ordered, where Metal's raster order
  // groups give a pixel what the draws before it stored
  MTL_SM50_SHADER_ARGUMENT_LOAD_ACCESS = 1 << 12,
};

// a constant buffer's first row the shader might read, relative to its bound window
#define SM50_CONSTANT_BUFFER_ROWS 4096
#define MTL_SM50_SHADER_ARGUMENT_FIRST_ROW_SHIFT 16

// a texture argument's stand-in for an unbound texture: its Metal texture type (MTLTextureType) and the type it is
// read and written as, which name the texture the runtime binds in its place
#define MTL_SM50_SHADER_ARGUMENT_TEXTURE_TYPE_SHIFT 16
#define MTL_SM50_SHADER_ARGUMENT_SAMPLE_TYPE_SHIFT 20
enum SM50_SAMPLE_TYPE : uint32_t {
  SM50_SAMPLE_FLOAT,
  SM50_SAMPLE_UINT,
  SM50_SAMPLE_INT,
};

struct MTL_SM50_SHADER_ARGUMENT {
  SM50BindingType Type;
  /**
  bind point of it's corresponding resource space
  constant buffer:    cb1 -> 1
  srv:                t10 -> 10
  uav:                u0  -> 0
  sampler:            s2  -> 2
  */
  uint32_t SM50BindingSlot;
  enum MTL_SM50_SHADER_ARGUMENT_FLAG Flags;
  uint32_t StructurePtrOffset;
};

enum MTL_TESSELLATOR_OUTPUT_PRIMITIVE {
  MTL_TESSELLATOR_OUTPUT_POINT = 1,
  MTL_TESSELLATOR_OUTPUT_LINE = 2,
  MTL_TESSELLATOR_OUTPUT_TRIANGLE_CW = 3,
  MTL_TESSELLATOR_TRIANGLE_CCW = 4
};

struct MTL_TESSELLATOR_REFLECTION {
  uint32_t Partition;
  float MaxFactor;
  enum MTL_TESSELLATOR_OUTPUT_PRIMITIVE OutputPrimitive;
  uint32_t Domain; /* D3D11_SB_TESSELLATOR_DOMAIN */
};

struct MTL_GEOMETRY_SHADER_PASS_THROUGH {
  uint8_t RenderTargetArrayIndexReg;
  uint8_t RenderTargetArrayIndexComponent;
  uint8_t ViewportArrayIndexReg;
  uint8_t ViewportArrayIndexComponent;
};

struct MTL_GEOMETRY_SHADER_REFLECTION {
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t GSPassThrough;
  };
  uint32_t Primitive;
  uint32_t InstanceCount;
  /* whether a conservative rasterizer can grow the triangles it emits: three vertices for each, as many as its strip
     of the most vertices has, fit a mesh (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's conservative) */
  uint32_t ConservativeFits;
  /* whether every invocation emits and cuts the same on each stream, its code having no branches, and no more than
     its maxvertexcount: stream output then knows each invocation's primitives before it runs
     (SM50_SHADER_STREAM_OUTPUT_DATA's single_pass) */
  uint32_t FixedEmits;
  /* the invocations a mesh threadgroup of the geometry pipeline runs, one a thread, where it rasterizes what the
     shader emits as it is (neither conservative nor streaming output): as many as fit a Metal mesh, at least one.
     SM50GeometryMeshInvocations gives a pipeline's */
  uint32_t MeshInvocations;
  /* what it emits, a D3D10_SB_PRIMITIVE_TOPOLOGY (whose values D3D_PRIMITIVE_TOPOLOGY shares), and whether the
     lines, or the triangles' edges, fit a mesh as SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's diamond_lines
     quadrilaterals, four vertices and two triangles each */
  uint32_t OutputTopology;
  uint32_t DiamondFits;
};

struct MTL_POST_TESSELLATOR_REFLECTION {
  /* the bytes of a vertex of the domain shader's in a mesh */
  uint32_t MeshVertexSize;
};

struct MTL_PIXEL_SHADER_REFLECTION {
  uint32_t ValidRenderTargets;
  uint32_t HasCoverageOutput;
  uint32_t SintRenderTargets;
  uint32_t UintRenderTargets;
  uint32_t HasCoverageInput;
  /* the input registers the shader takes flat (integers among them), and those it interpolates without perspective:
     what a conservative rasterizer's dilated vertices extrapolate (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA) */
  uint32_t FlatInputs;
  uint32_t NoPerspectiveInputs;
  /* the shader runs for each pixel or sample whatever the shading rate: it runs per sample, outputs depth or stencil
     reference, or evaluates its inputs where it chooses */
  uint32_t FineShading;
  /* the shader reads barycentrics (SV_Barycentrics) */
  uint32_t Barycentrics;
  /* the shader reads SV_PrimitiveID */
  uint32_t PrimitiveID;
  /* the shader outputs depth (SV_Depth, SV_DepthGreaterEqual or SV_DepthLessEqual) */
  uint32_t DepthOutput;
  /* the depth and stencil tests run before the shader ([earlydepthstencil]): its discards leave them done */
  uint32_t EarlyTests;
  /* the shader may discard */
  uint32_t Discards;
  /* the shader reads inputs at each vertex (GetAttributeAtVertex), which only a primitive of the original vertices has */
  uint32_t VertexValues;
  /* the shader reads SV_InnerCoverage */
  uint32_t InnerCoverage;
  /* the shader reads SV_Position.z, which a depth bias moves (SM50_SHADER_PSO_PIXEL_SHADER_DATA's depth_bias) */
  uint32_t PositionDepth;
};

struct MTL_VERTEX_SHADER_REFLECTION {
  uint32_t VertexID;
  /* no viewport array index in the vertex function's outputs */
  uint32_t FixedViewport;
};

struct MTL_SHADER_REFLECTION {
  uint32_t ConstanttBufferTableBindIndex;
  uint32_t ArgumentBufferBindIndex;
  uint32_t NumConstantBuffers;
  uint32_t NumArguments;
  union {
    uint32_t ThreadgroupSize[3];
    struct MTL_VERTEX_SHADER_REFLECTION VertexShader;
    struct MTL_TESSELLATOR_REFLECTION Tessellator;
    struct MTL_GEOMETRY_SHADER_REFLECTION GeometryShader;
    struct MTL_POST_TESSELLATOR_REFLECTION PostTessellator;
    /**
    \deprecated for compatibility, use PixelShader.ValidRenderTargets instead
     */
    uint32_t PSValidRenderTargets;
    struct MTL_PIXEL_SHADER_REFLECTION PixelShader;
  };
  uint16_t ConstantBufferSlotMask;
  uint16_t SamplerSlotMask;
  /* any stream in this stage's output signature declares SV_Position */
  uint32_t PositionOutput;
  uint64_t UAVSlotMask;
  uint64_t SRVSlotMaskHi;
  uint64_t SRVSlotMaskLo;
  uint32_t NumOutputElement;
  uint32_t ThreadsPerPatch;
  uint32_t ArgumentTableQwords;
  /* how many cull distances the stage outputs, and clip distances */
  uint32_t CullDistances;
  uint32_t ClipDistances;
  /* a compute shader whose threadgroups wait for one another (a loop reads globally coherent memory): as many of them
     as the GPU keeps at once run its dispatch (SM50_SHADER_FLAG_RESIDENT_GROUPS) */
  uint32_t GroupsWorkTogether;
  /* one of them whose coherent loop has a group barrier, which its threads keep their state across: on Apple9 GPUs (before Apple10) its
     dispatch runs no more than 512 threads per core at once, where more can stall (GroupsAtOnce); a group of 1024
     threads still runs one per core */
  uint32_t GroupsStateAcrossBarrier;
  /* a compute shader with 64-bit atomics on resources that take locks (not all split into 32-bit atomics), which wait
     for the threadgroups that hold them: where they take locks its dispatch runs as GroupsWorkTogether's. Metal promises progress only
     between the SIMD-groups of one threadgroup (Metal Shading Language, kernel function input attributes), and a
     holder waits behind the spinning SIMD-groups of the other threadgroups that share its GPU core */
  uint32_t DeviceAtomics64;
  /* every one of them an unsigned minimum or maximum without a result, which a GPU with native 64-bit min and max runs
     without a lock */
  uint32_t DeviceAtomics64Native;
  /* a mesh shader's triangles a Metal mesh can grow for conservative rasterization (SM50_SHADER_MESH_SHADER_DATA's
     triangles), 0 where it cannot: lines, a shader that writes resources (its group runs once a slice), or outputs too
     large; and the most primitives it outputs */
  uint32_t MeshConservativeTriangles;
  uint32_t MeshMaxPrimitives;
  /* a vertex or geometry shader's SV_ShadingRate: its varying, as 1 + register * 4 + component, or 0 */
  uint32_t ShadingRateOutput;
  /* the primitives a geometry or mesh shader puts out, or the tessellator after a hull shader: D3D_PRIMITIVE's point
     (1), line (2) or triangle (3); 0 for other stages, whose primitives are those that came in */
  uint32_t OutputPrimitive;
  /* a mesh or amplification shader's payload, in bytes, as its metadata declares it */
  uint32_t MeshPayloadSize;
  uint32_t UsesRayQuery;
};

#if defined(__LP64__) || defined(_WIN64)
typedef void *sm50_ptr64_t;
#else
typedef struct sm50_ptr64_t {
  uint64_t impl;

#ifdef __cplusplus
  sm50_ptr64_t() {
    impl = 0;
  }

  sm50_ptr64_t(void * ptr) {
    impl = (uint64_t)ptr;
  }

  sm50_ptr64_t(uint64_t v) {
    impl = v;
  }

  operator uint64_t () const {
    return impl;
  }
#endif

} sm50_ptr64_t;
#endif

typedef sm50_ptr64_t sm50_shader_t;
typedef sm50_ptr64_t sm50_bitcode_t;
typedef sm50_ptr64_t sm50_error_t;

#ifdef _WIN32
#ifdef WIN_EXPORT
#define AIRCONV_API __declspec(dllexport)
#else
#define AIRCONV_API __declspec(dllimport)
#endif
#else
#define AIRCONV_API __attribute__((sysv_abi))
#endif

struct SM50_COMPILED_BITCODE {
  sm50_ptr64_t Data;
  uint64_t Size;
};

#ifdef __cplusplus

inline uint32_t
GetArgumentIndex(SM50BindingType Type, uint32_t SM50BindingSlot) {
  switch (Type) {
  // a constant buffer's pointer, then its size
  case SM50BindingType::ConstantBuffer:
    return SM50BindingSlot * 2;
  case SM50BindingType::Sampler:
    return SM50BindingSlot + 32;
  case SM50BindingType::SRV:
    return SM50BindingSlot * 3 + 128;
  case SM50BindingType::UAV:
    return SM50BindingSlot * 3 + 512;
  }
};

inline uint32_t GetArgumentIndex(struct MTL_SM50_SHADER_ARGUMENT &Argument) {
  return GetArgumentIndex(Argument.Type, Argument.SM50BindingSlot);
};

extern "C" {
#endif

enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE {
  SM50_SHADER_COMMON = 2,
  SM50_SHADER_PSO_PIXEL_SHADER = 3,
  SM50_SHADER_IA_INPUT_LAYOUT = 4,
  SM50_SHADER_GS_PASS_THROUGH = 5,
  SM50_SHADER_PSO_GEOMETRY_SHADER = 6,
  SM50_SHADER_PSO_TESSELLATOR = 7,
  SM50_SHADER_ROOT_SIGNATURE = 8,
  SM50_SHADER_ROOT_SIGNATURE2 = 9,
  SM50_SHADER_STREAM_OUTPUT = 10,
  SM50_SHADER_MESH_SHADER = 11,
  SM50_SHADER_RAY_SHADER = 12,
  SM50_SHADER_LIBRARIES = 13,
  SM50_SHADER_ROOT_CONSTANTS = 14,
  SM50_SHADER_ARGUMENT_TYPE_MAX = 0xffffffff,
};

struct SM50_SHADER_COMPILATION_ARGUMENT_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct SM50_STREAM_OUTPUT_ELEMENT2 {
  uint32_t reg_id;
  uint32_t component;
  uint32_t stream;
  uint32_t output_slot;
  uint32_t offset;
};

/* a mesh shader names its outputs as the pixel shader's inputs of the same semantics (null without one) */
struct SM50_SHADER_MESH_SHADER_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  const void *pixel_shader_bytecode;
  /* conservative rasterization of the mesh shader's triangles (as SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's): a D3D
     group's mesh is made by `slices` Metal mesh threadgroups, each growing `triangles` of its triangles
     (MTL_SHADER_REFLECTION's MeshConservativeTriangles). with an amplification shader
     (`amplified`), its grid's x has `slices` threadgroups for each of the D3D grid's; without one the pipeline's object
     function launches them, and gives the group's ID as the payload (ConservativeObject) */
  bool conservative;
  bool amplified;
  uint32_t triangles;
  uint32_t slices;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool barycentrics;
};

/* a DXIL library compiles one function at a time: its ray tracing shader `name`, as a visible function of a ray
   tracing pipeline (airconv_ray.h). SM50_SHADER_ROOT_SIGNATURE is the shader's global root signature, and
   SM50_SHADER_ROOT_SIGNATURE2 its local one, whose arguments are in its shader record */
struct SM50_SHADER_RAY_SHADER_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  const char *name;
};

/* a ray tracing shader of a DXIL library. `kind` is DXIL's shader kind */
enum SM50_RAY_SHADER_KIND {
  SM50_RAY_SHADER_RAY_GENERATION = 7,
  SM50_RAY_SHADER_INTERSECTION = 8,
  SM50_RAY_SHADER_ANY_HIT = 9,
  SM50_RAY_SHADER_CLOSEST_HIT = 10,
  SM50_RAY_SHADER_MISS = 11,
  SM50_RAY_SHADER_CALLABLE = 12,
};

/* what a ray tracing shader, or a function it calls, may call: TraceRay, CallShader, a function its library does not
   define, which may call either. only a shader that calls such a function is converted with the functions of the
   libraries it is given (SM50_SHADER_LIBRARIES) */
enum SM50_RAY_SHADER_CALLS {
  SM50_RAY_SHADER_CALLS_TRACE = 1,
  SM50_RAY_SHADER_CALLS_CALLABLE = 2,
  SM50_RAY_SHADER_CALLS_LIBRARY = 4,
};

struct SM50_RAY_SHADER_INFO {
  uint32_t kind;
  uint32_t payload_size;   /* of its payload, or a callable shader's parameter */
  uint32_t attribute_size; /* of a hit's attributes */
  uint32_t calls;          /* SM50_RAY_SHADER_CALLS */
};

/* the functions of a ray tracing pipeline's runtime that call its shaders (mullion_ray.metal, MullionRayRole):
   one for ray generation shaders, closest hit and miss shaders, any hit shaders, intersection shaders and callable
   shaders */
enum SM50_RAY_DISPATCHER {
  SM50_RAY_DISPATCHER_GENERATION,
  SM50_RAY_DISPATCHER_CLOSEST,
  SM50_RAY_DISPATCHER_ANY_HIT,
  SM50_RAY_DISPATCHER_INTERSECTION,
  SM50_RAY_DISPATCHER_CALLABLE,
  SM50_RAY_DISPATCHER_COUNT,
};

/* a shader a dispatcher calls directly: its slot in the pipeline's function table and its Metal function */
struct SM50_RAY_DISPATCHED_SHADER {
  uint32_t slot;
  char name[60];
};

struct SM50_SHADER_STREAM_OUTPUT_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t num_elements;
  const struct SM50_STREAM_OUTPUT_ELEMENT2 *elements;
  uint32_t strides[4];
  uint32_t rasterized_stream; /* ~0u for none */
  bool counting;
  /* one pass, without a counting one: each object threadgroup's primitives follow from its place, when its input has
     no strip cuts and is not assembled (a triangle strip with adjacency) and every geometry invocation emits the same
     (MTL_GEOMETRY_SHADER_REFLECTION's FixedEmits). the draw's filled sizes are in its scratch first
     (SM50StreamOutputSinglePass) */
  bool single_pass;
};

/* what a stream output draw binds at SM50_BINDING_INDEX_STREAM_OUTPUT0: each slot's buffer, size and BufferFilledSize
   address (0 when unbound), and a scratch area zeroed for the draw: the filled sizes as the draw starts (4 qwords),
   then per stream each object threadgroup's primitive total, each block's of 1 << SM50_STREAM_OUTPUT_BLOCK_SHIFT
   groups, then each geometry invocation's (SM50StreamOutputScratch) */
enum { SM50_STREAM_OUTPUT_BLOCK_SHIFT = 10 };
struct SM50_STREAM_OUTPUT_TARGETS {
  uint64_t address[4];
  uint64_t size[4];
  uint64_t filled[4];
  uint64_t scratch;
  uint32_t warps;     /* object threadgroups per instance */
  uint32_t instances;
  uint64_t statistics[4]; /* per stream, an active query's D3D12_QUERY_DATA_SO_STATISTICS to add to, or 0 */
};
/* the bytes of a draw's scratch area before the invocations' counts, which it starts with zeroed, for `groups` object
   threadgroups */
static inline uint64_t
SM50StreamOutputZeroed(uint64_t groups) {
  return 8 * 4 + 4 * 4 * (groups + ((groups + (1u << SM50_STREAM_OUTPUT_BLOCK_SHIFT) - 1) >> SM50_STREAM_OUTPUT_BLOCK_SHIFT));
}
/* whether a pipeline's stream output of `primitive` (D3D10_SB_PRIMITIVE) lists or strips may run in one pass
   (SM50_SHADER_STREAM_OUTPUT_DATA's single_pass): `cuts` is whether an index may cut its strips, and `fixed` whether
   it has no geometry shader or one that emits fixed (MTL_GEOMETRY_SHADER_REFLECTION's FixedEmits). its scratch is
   the filled sizes alone */
static inline bool
SM50StreamOutputSinglePass(uint32_t primitive, bool strip, bool cuts, bool fixed) {
  /* D3D10_SB_PRIMITIVE_TRIANGLE_ADJ: a triangle strip with adjacency */
  return fixed && !(strip && (cuts || primitive == 7));
}
/* the payload of a one-pass stream output pipeline without a geometry shader that rasterizes nothing: its object
   stage streams each vertex out from the thread that ran it, and starts no mesh threadgroups, so it passes nothing on */
enum { SM50_STREAM_OUTPUT_DIRECT_PAYLOAD_SIZE = 16 };
static inline bool
SM50StreamOutputDirect(bool single_pass, bool geometry_shader, bool pass_through) {
  return single_pass && !geometry_shader && !pass_through;
}
/* the bytes of the whole area, for object threadgroups of at most `invocations` geometry invocations each */
static inline uint64_t
SM50StreamOutputScratch(uint64_t groups, uint32_t invocations) {
  return SM50StreamOutputZeroed(groups) + 4 * 4 * groups * invocations;
}
/* after a tessellator a group is a draw instance's patch group, of at most `workloads` workloads (the hull stage's
   object threadgroup's), each of `invocations` geometry invocations (one for each primitive a workload may have and
   each geometry instance): the zeroed part has each workload's total after the blocks', and the invocations' counts
   follow it */
static inline uint64_t
SM50StreamOutputTessellationZeroed(uint64_t groups, uint32_t workloads) {
  return SM50StreamOutputZeroed(groups) + 4 * 4 * groups * workloads;
}
static inline uint64_t
SM50StreamOutputTessellationScratch(uint64_t groups, uint32_t workloads, uint32_t invocations) {
  return SM50StreamOutputTessellationZeroed(groups, workloads) + 4 * 4 * groups * workloads * (uint64_t)invocations;
}

/* a texel buffer's metadata qword is its first element, in the view's Metal texels, then its element count. Metal has
   no 96-bit pixel format, so an R32G32B32 view is one of R32 texels, three to an element, marked by the count's top
   bit: a view has at most 2^27 elements (D3D11_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP) */
#define SM50_TEXEL_BUFFER_METADATA_RGB32 (1u << 31)
// in the low 32 bits of a texel buffer's metadata: Metal cannot create a texture buffer view on a placement sparse
// buffer, so the descriptor stores this bit | WMTPixelFormat in the low half and shaders load/store through the
// buffer's raw GPU address in padding[1]
#define SM50_TEXEL_BUFFER_METADATA_SPARSE (1u << 31)
/* last qword of a raw or structured buffer descriptor, including null views. a typed buffer's address
   has the top bit clear. low bits give the number of 32-bit components minus one for a typed access. */
#define SM50_TEXEL_BUFFER_RAW (1ull << 63)
#define SM50_TEXEL_BUFFER_RAW_COMPONENTS 3u
// a texture's or texel buffer's metadata: its texture stands for an unbound one, and what it answers is dropped. the
// bit is above every array length, W slice and element count the metadata holds
#define SM50_TEXTURE_METADATA_UNBOUND (1ull << 62)

/* the sampler metadata qword that shaders read next to the sampler states: MipLODBias as a signed 16-bit LOD in
   bits 0-15, then whether the minification, magnification and mip filters are linear and MaxAnisotropy (1 unless the
   filter is anisotropic), then the reduction a shader emulates (SM50_SAMPLER_REDUCTION) and the address mode of w, then
   MinLOD and (the largest LOD field value - MaxLOD) as unsigned LOD fields, then the comparison function
   (WMTCompareFunction), then the address modes of u and v as u + SM50_SAMPLER_ADDRESS_COUNT * v. LODs have D3D's 8
   fractional bits (D3D11.3 7.18.16). ROUNDS_MIPS_UP marks a bias that has SM50_SAMPLER_LOD_STEP added, one step of the
   GPU's LOD in those units: a nearest mip filter then takes the upper of two equally near mips, as D3D's does */
#define SM50_SAMPLER_LOD_STEP 4
enum SM50_SAMPLER_METADATA {
  SM50_SAMPLER_METADATA_LOD_FRACTION_BITS = 8,
  SM50_SAMPLER_METADATA_LOD_BITS = 12, /* up to LOD 15.996, past the last mip of a 16384 texel texture */
  SM50_SAMPLER_METADATA_MIN_LINEAR = 16,
  SM50_SAMPLER_METADATA_MAG_LINEAR = 17,
  SM50_SAMPLER_METADATA_MIP_LINEAR = 18,
  SM50_SAMPLER_METADATA_ANISOTROPY = 19,
  SM50_SAMPLER_METADATA_ANISOTROPY_BITS = 5,
  SM50_SAMPLER_METADATA_REDUCTION = 24,
  SM50_SAMPLER_METADATA_REDUCTION_BITS = 2,
  SM50_SAMPLER_METADATA_ADDRESS_W = 26,
  SM50_SAMPLER_METADATA_ADDRESS_W_BITS = 3,
  SM50_SAMPLER_METADATA_ROUNDS_MIPS_UP = 29,
  SM50_SAMPLER_METADATA_MIN_LOD = 32,
  SM50_SAMPLER_METADATA_MAX_LOD = 44,
  SM50_SAMPLER_METADATA_COMPARE = 56,
  SM50_SAMPLER_METADATA_ADDRESS = 59,
};

/* the view location qword after its format range: bit 7 of the first mip byte is spare (D3D12_REQ_MIP_LEVELS) */
enum SM50_TEXTURE_VIEW_METADATA : uint64_t {
  SM50_TEXTURE_VIEW_METADATA_FIRST_MIP_BITS = 7,
  SM50_TEXTURE_VIEW_METADATA_SPARSE_WRITE = 1ull << SM50_TEXTURE_VIEW_METADATA_FIRST_MIP_BITS,
  /* the spare bits above the other fields: log2 of the 16 KB page's tile width, height and depth, where Metal takes a
     writable sparse texture's residency coordinates in such tiles. a width of 0 is no such GPU */
  SM50_TEXTURE_VIEW_METADATA_RESIDENCY_WIDTH = 12,
  SM50_TEXTURE_VIEW_METADATA_RESIDENCY_HEIGHT = 28,
  SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH0 = 15,
  SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH1 = 31,
  SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH2 = 47,
};

/* the low word of a multisample texture's metadata: a one-sample view, which reads a regular texture since Metal's
   MS textures need more than one sample (D3D11.3 22.4.7), the center pattern, whose samples all lie at the pixel
   center (19.2.4.1), and paired samples, each of the texture's standing for two of the resource's: a count every
   device has (8 at feature level 11_0) where the GPU has half of it. a nonzero plane count marks a view of planes: a
   2D array of a layer per slice and sample, slice * count + sample, for a resource shaders write samples of (SM 6.7's
   writable MSAA textures), as Metal has no shader writes to a multisample texture. its shader resource views also set
   SINGLE, and its unordered access views are all such views. it keeps PAIRED for the positions of its samples, whose
   planes hold the resource's own */
enum SM50_TEXTURE_MULTISAMPLE_METADATA : uint64_t {
  SM50_TEXTURE_MULTISAMPLE_METADATA_SINGLE = 1 << 0,
  SM50_TEXTURE_MULTISAMPLE_METADATA_CENTERED = 1 << 1,
  SM50_TEXTURE_MULTISAMPLE_METADATA_PAIRED = 1 << 2,
  SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT = 8,
  SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT_MASK = 0xff,
};

/* a minimum or maximum filter (D3D12_FILTER_REDUCTION_TYPE_MINIMUM, _MAXIMUM): the texels the filter would weight
   above zero, reduced per channel. Metal's samplers average them, so the shader reads and reduces them itself */
enum SM50_SAMPLER_REDUCTION {
  SM50_SAMPLER_REDUCTION_NONE,
  SM50_SAMPLER_REDUCTION_MINIMUM,
  SM50_SAMPLER_REDUCTION_MAXIMUM,
};

/* WMTSamplerAddressMode, with one border */
enum SM50_SAMPLER_ADDRESS {
  SM50_SAMPLER_ADDRESS_CLAMP,
  SM50_SAMPLER_ADDRESS_MIRROR_ONCE,
  SM50_SAMPLER_ADDRESS_REPEAT,
  SM50_SAMPLER_ADDRESS_MIRROR,
  SM50_SAMPLER_ADDRESS_BORDER,
  SM50_SAMPLER_ADDRESS_COUNT,
};

/* a sampler descriptor's fourth qword: the address of its SM50_SAMPLER_BORDER, or 0 for Metal's own border colors. the
   sampler state borders in transparent black and its twin in opaque white, so per channel their difference is the
   border's weight in the filter. a texture read with it carries its format's range (D3D11.3 7.18.9.1) as two floats,
   low and high, in its descriptor's third qword */
struct SM50_SAMPLER_BORDER {
  uint64_t white_sampler;
  /* 1: `color` holds the bits of integers (D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR), which an integer texture takes as
     they are, unclamped; 0: floats, which an integer texture converts */
  uint64_t integer;
  float color[4];
};

enum SM50_SHADER_FLAG {
  SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO = 1 << 0,
  SM50_SHADER_FLAG_DEFUSE_FMA = 1 << 1,
  /* the device has no 64-bit atomics (before Apple8): its 64-bit minimum and maximum take locks as the others do */
  SM50_SHADER_FLAG_NO_ATOMIC_MINMAX64 = 1 << 2,
  /* culling a line of a mesh line strip culls the next one too (before Apple9): a culled line collapses instead */
  SM50_SHADER_FLAG_COLLAPSE_CULLED_LINES = 1 << 3,
  /* a group sync does not make globallycoherent memory visible to other groups (before Apple9): in shaders whose
     groups work together, each group sync takes a device-scope fence */
  SM50_SHADER_FLAG_COHERENT_GROUP_SYNC = 1 << 5,
  /* no sampler has a border color Metal lacks (SM50_SAMPLER_BORDER): samples leave out the custom border's emulation */
  SM50_SHADER_FLAG_NO_CUSTOM_BORDER = 1 << 6,
  /* no sampler reduces where Metal cannot (SM50_SAMPLER_REDUCTION): samples leave out the minimum and maximum filters'
     emulation */
  SM50_SHADER_FLAG_NO_MINMAX_FILTER = 1 << 9,
  /* no sampler compares point-filtered texels with EQUAL or NOT_EQUAL: SampleCmpLevelZero leaves out ComparePointAtZero */
  SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO = 1 << 10,
  /* no sampler filters anisotropically (MaxAnisotropy > 1): SampleImplicit leaves out anisotropic gradient emulation */
  SM50_SHADER_FLAG_NO_ANISO_BIAS = 1 << 11,
  /* a view instanced pipeline draws once for each view (D3D12 View Instancing, tier 1): SV_ViewID is the view, and the
     stage before the rasterizer adds its location to the render target array index and the viewport index it outputs,
     0 where it outputs none (SM50_BINDING_INDEX_VIEW_INSTANCE). without it SV_ViewID is 0 */
  SM50_SHADER_FLAG_VIEW_INSTANCING = 1 << 12,
  /* Metal shader validation rejects reads of shader-global constants on pipelines supporting indirect command
     buffers, even for direct draws and dispatches */
  SM50_SHADER_FLAG_GUARD_CBUFFER_LOADS = 1 << 13,
  /* the backend compiler of an object or mesh shader with a payload crashes when an indirect buffer argument's offset
     0 is never loaded (AGXMetalG14G, XPC_ERROR_CONNECTION_INTERRUPTED; before Apple9): load it once */
  SM50_SHADER_FLAG_TOUCH_INDIRECT_BUFFERS = 1 << 14,
  /* no anisotropic sampler carries a non-zero MipLODBias: plain Sample without shader bias leaves out gradient
     emulation */
  SM50_SHADER_FLAG_NO_BIASED_ANISO = 1 << 15,
  /* SM50_BINDING_INDEX_DRAW_ARGUMENTS holds StartVertexLocation or BaseVertexLocation for SV_VertexID */
  SM50_SHADER_FLAG_BOUND_VERTEX_BASE = 1 << 16,
  /* the encoder backs the first row read in each constant buffer with real or zero storage */
  SM50_SHADER_FLAG_RESIDENT_FIRST_ROW = 1 << 17,
  /* a compute shader whose groups wait for one another (GroupsWorkTogether, DeviceAtomics64): Metal dispatches no more
     threadgroups than the GPU keeps at once, along x. the dispatch (SM50_BINDING_INDEX_DISPATCH_GROUPS) goes in rounds
     of that many groups, and each threadgroup runs one of every round */
  SM50_SHADER_FLAG_RESIDENT_GROUPS = 1 << 18,
  /* the scene header points to a Mullion BVH, traversed by the shader */
  SM50_SHADER_FLAG_COMPUTE_RAYS = 1 << 20,
  /* the host has Metal 3.2 (AIR 2.7) only, macOS 15: the converter emits Metal 3.2 modules and refuses inputs that
     need Metal 4's shading language (SV_Barycentrics, per-vertex inputs) */
  SM50_SHADER_FLAG_METAL32 = 1 << 21,
};

/* what a view instanced draw binds at SM50_BINDING_INDEX_VIEW_INSTANCE for each of its views */
struct SM50_VIEW_INSTANCE {
  uint32_t view;
  uint32_t render_target_array_index;
  uint32_t viewport_array_index;
  uint32_t padding;
};

struct SM50_SHADER_COMMON_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_SHADER_FLAG flags;
  /* the device's SIMD-group width (a compute pipeline's thread execution width), for vertex shaders' waves; 0 when
     unknown */
  uint32_t simd_width;
};

#define SM50_PIXEL_FORMAT_CHANNELS (1u << 16)
#define SM50_PIXEL_FORMAT_CHANNEL(format, channel) (((format) >> (8 + 2 * (channel))) & 3)

enum SM50_BLEND_MODE : uint8_t {
  SM50_BLEND_NATIVE,
  SM50_BLEND_PRECISE, /* preserve NaNs and signed zeros in the fixed-function blend (D3D11.3 17.5) */
  SM50_BLEND_LOGIC,
};

/* a logic op applies to all UINT targets. each channel keeps its own low bits (D3D11.3 17.7) */
struct SM50_SHADER_BLEND {
  enum SM50_BLEND_MODE mode;
  uint8_t logic_op;
  uint8_t logic_targets;
  uint8_t bits[8][4];
#ifdef __cplusplus
  bool operator==(const SM50_SHADER_BLEND &) const = default;
#endif
};

/* at multiple samples Metal drops texture writes with early tests. change their timing only when equivalent */
enum SM50_PIXEL_TESTS : uint8_t {
  SM50_PIXEL_TESTS_DECLARED,
  SM50_PIXEL_TESTS_LATE,
  SM50_PIXEL_TESTS_LATE_FOR_STORES,
  SM50_PIXEL_TESTS_ATOMIC_STORES,
};

/* R32 integer UAV with shader atomic usage. bit 62 of the third descriptor word for a typed buffer
   (above its byte length), or the fourth for a texture (above its mip) */
#define SM50_UAV_ATOMIC_STORE (1ull << 62)

/* pointer-free so a WoW64 argument carries the same state */
struct SM50_PIXEL_SHADER_STATE {
  uint32_t sample_mask;
  bool dual_source_blending;
  bool disable_depth_output;
  /** MTLPixelFormat in the low 8 bits; with SM50_PIXEL_FORMAT_CHANNELS, SM50_PIXEL_FORMAT_CHANNEL names the output
      component each stored channel takes */
  uint32_t pixel_formats[8];
  bool pipeline_statistics;
  /** o0.a becomes the coverage mask, for a render target 0 Metal takes no alpha-to-coverage with */
  bool alpha_to_coverage;
  /** the render target samples all lie at the pixel center (D3D11.3 19.2.4.1) */
  bool centered_samples;
  /** one sample rasterizes for render targets of more (ForcedSampleCount 1, D3D11.3 3.5.6.2) */
  bool single_raster_sample;
  /** number of raster samples that each stand for a pair of D3D samples, zero for unpaired */
  uint8_t paired_samples;
  /* how many clip distances reach the shader as varyings, to test at each sample (D3D11.3 15.4.1) */
  uint32_t clip_distances;
  /* how many cull distances reach the shader as SM50_CULL_VARYING's: it discards every pixel of a primitive they cull,
     before anything else it does (D3D11.3 15.4.2) */
  uint32_t cull_distances;
  /* and writes the depth it would take, where the pipeline clamps depth (DepthClipEnable off): Metal clamps what a
     function that may discard interpolates past the depth range wrongly, and what one writes as it should */
  bool cull_depth;
  struct SM50_SHADER_BLEND blend;
  /* the depth bounds test, which a GPU without it has the pixel shader do: at SM50_BINDING_INDEX_DEPTH_BOUNDS_SAMPLES a
     byte for each pixel holds, a bit for each sample, the samples whose depth is in the bounds, and at
     SM50_BINDING_INDEX_DEPTH_BOUNDS whether the draw tests and the bytes' row pitch; a pixel of none is discarded and
     the others keep only those samples */
  bool depth_bounds;
  enum SM50_PIXEL_TESTS tests;
  /* conservative rasterization: the pixel shader runs only where the pixel's square overlaps the primitive the mesh
     stage passes on in SM50_CONSERVATIVE_VARYINGS (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's conservative), takes every
     sample as covered, and divides its perspective inputs by SM50_CONSERVATIVE_RCP_W's */
  bool conservative;
  /* variable rate shading (D3D12 Variable Rate Shading, tier 2): a pixel shader of coarse pixels, two wide or high at
     most, whose rate is SM50_SHADING_RATE's at SM50_BINDING_INDEX_SHADING_RATE combined with the primitive's and the
     image's. it does nothing where MTL_PIXEL_SHADER_REFLECTION's FineShading */
  bool coarse_shading;
  /* the primitive's rate, the varying of the stage before (MTL_SHADER_REFLECTION's ShadingRateOutput), or 0 */
  uint32_t shading_rate_varying;
  /* lines reach the rasterizer as quadrilaterals (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's quad_lines), whose
     barycentrics are SM50_BARYCENTRIC_ROWS */
  bool quad_lines;
  /* lines reach the rasterizer as SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's diamond_lines: the shader runs only on the
     pixels the diamond rule covers, of the line whose snapped ends are SM50_CONSERVATIVE_VARYINGS' first four, takes
     every sample as covered, divides its perspective inputs by SM50_CONSERVATIVE_RCP_W's, and takes the fifth for its
     position's z and depth: such a pixel shader forces no early tests */
  bool diamond_lines;
  /* the triangle's depth bias comes from the mesh stage (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's depth_bias) and is
     added to SV_Position's z */
  bool depth_bias;
  /* with conservative: the mesh stage passes on the polygon of the pixels the primitive touches
     (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's conservative_hull), so the shader tests no pixel, and writes the depth
     only where Metal would clamp it otherwise: when the shader may discard or change its coverage, or writes memory */
  bool conservative_hull;
  /* with conservative, at one raster sample: a target-independent rasterizer's sample count (ForcedSampleCount over 1
     with render targets, D3D11.3 3.5.6.2, or without targets one the GPU does not rasterize, 3.5.6.4), whose standard
     pattern the shader finds covered by the polygon itself. its coverage input, centroids and inputs at a sample are
     of that pattern; a pixel of no sample covered is discarded, and the target's one sample written by any other. 0
     for none */
  uint32_t forced_samples;
  /* with forced_samples: the pattern is SM50_SAMPLE_PATTERN's where that has as many samples (D3D12) */
  bool programmable_samples;
  /* the depth attachment is D24, which Metal keeps in Depth32Float: a written depth is rounded to 24 bits after its
     clamp, as the output merger does before its test (D3D11.3 17.11) */
  bool unorm24_depth;
#ifdef __cplusplus
  bool operator==(const SM50_PIXEL_SHADER_STATE &) const = default;
#endif
};

struct SM50_SHADER_PSO_PIXEL_SHADER_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  struct SM50_PIXEL_SHADER_STATE state;
};

/* conservative rasterization's per-primitive varyings, flat floats named "mullion_conservative0" and on: the corners
   of the polygon the rasterizer takes in the window (x, y each), the triangle as clipped, the last repeated where it
   has fewer */
#define SM50_CONSERVATIVE_CORNERS 5
#define SM50_CONSERVATIVE_VARYINGS (2 * SM50_CONSERVATIVE_CORNERS)
/* then the reciprocal of the primitive's w, "mullion_conservative10" to 13, for the pixel shader's inputs at the
   center, at the centroid, at the sample and where it evaluates them. the grown triangle's points have a w of 1, so
   what Metal interpolates is linear in the window: their inputs are what is, an input over w, the points' own 1/w */
#define SM50_CONSERVATIVE_RCP_W 4
/* what a mesh stage whose triangles are not the primitive's (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's quad_lines)
   passes a pixel shader that reads barycentrics: each point's weights of the primitive's corners times its 1/w, then
   the weights, floats named "mullion_barycentrics0" to 5, which Metal interpolates linearly in the window */
#define SM50_BARYCENTRIC_ROWS 6
/* the points of a conservative hull, the clipped polygon grown by the pixel's square: each of its
   SM50_CONSERVATIVE_CORNERS corners once, and once more for each quadrant its edges' normals turn through there, four
   in all (some of them repeated) */
#define SM50_CONSERVATIVE_HULL_POINTS (4 + SM50_CONSERVATIVE_CORNERS)
/* what a conservative rasterizer's or diamond line's mesh stage reads: the viewports by viewport array index (x, y,
   width, height), then whether the pipeline clips depth and whether its front faces are counterclockwise (1 or 0),
   and the faces it culls (0 none, 1 front, 2 back); then the depth bias a diamond line's mesh stage adds to a
   triangle's edges, as one with SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's depth_bias adds it to its triangles (D3D11.3
   15.10): DepthBias, SlopeScaledDepthBias, DepthBiasClamp, and the unit DepthBias counts, 0 where it follows the
   exponent of the primitive's largest z (mullion's DepthBiasUnit); then each
   viewport's MinDepth and MaxDepth */
struct SM50_CONSERVATIVE_VIEWPORTS {
  float viewports[16][4];
  float state[4];
  float bias[4];
  float depths[16][4];
};

/* what a coarse shading pixel shader binds at SM50_BINDING_INDEX_SHADING_RATE: RSSetShadingRate's rate and combiners,
   and the shading rate image's size in tiles, 0 without one; its bytes are at SM50_BINDING_INDEX_SHADING_RATE_IMAGE,
   a row of image_width after another */
struct SM50_SHADING_RATE {
  uint32_t base;
  uint32_t combiners[2];
  uint32_t image_width;
  uint32_t image_height;
};

struct SM50_IA_INPUT_ELEMENT {
  uint32_t reg;
  uint32_t slot;
  uint32_t aligned_byte_offset;
  /** WMTAttributeFormat */
  uint32_t format;
  uint32_t step_function;
  uint32_t step_rate;
};

enum SM50_INDEX_BUFFER_FORMAT {
  SM50_INDEX_BUFFER_FORMAT_NONE = 0,
  SM50_INDEX_BUFFER_FORMAT_UINT16 = 1,
  SM50_INDEX_BUFFER_FORMAT_UINT32 = 2,
  /* the index buffer binding holds the draw's D3D12_INDEX_BUFFER_VIEW, whose format (DXGI_FORMAT_R16_UINT, R32_UINT,
     or UNKNOWN for a draw without indices) is read per draw, as are D3D12_DRAW_ARGUMENTS or
     D3D12_DRAW_INDEXED_ARGUMENTS to match. a vertex stage always gets D3D12_DRAW_INDEXED_ARGUMENTS;
     UNKNOWN means Metal fetched the index. */
  SM50_INDEX_BUFFER_FORMAT_VIEW = 3,
};

struct SM50_SHADER_IA_INPUT_LAYOUT_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  const struct SM50_IA_INPUT_ELEMENT *elements;
};

struct SM50_SHADER_GS_PASS_THROUGH_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t DataEncoded;
  };
  bool RasterizationDisabled;
  /* the clip distances leave as varyings, which the pixel shader tests (SM50_SHADER_PSO_PIXEL_SHADER_DATA) */
  bool ClipDistanceVaryings;
  /* the cull distances leave as SM50_CULL_VARYING's too, which the pixel shader tests (SM50_SHADER_PSO_PIXEL_SHADER_DATA's
     cull_distances) */
  bool CullDistanceVaryings;
};

/* a cull distance a pipeline's pixel shader tests (SM50_SHADER_PSO_PIXEL_SHADER_DATA's cull_distances): each is a float
   varying "mullion_cull0" and on, 1 at a vertex whose distance is at least 0 and 0 at one behind it (negative or NaN),
   which the pixel shader takes linearly in the window. a primitive all of whose vertices are behind one has it 0 at
   each of its points, and its pixels and their neighbours in the quad; one with a vertex not behind it has it nonzero
   at each pixel, or else across the quad, as a nonzero affine function is zero on a line at most: the shader discards
   a pixel where one of the varyings and both its derivatives are 0. a primitive Metal clips keeps a nonzero point of
   it when it has one, as the points it adds lie between a corner and the next */
#define SM50_CULL_VARYING "mullion_cull"

/* an instance origin is strictly below the uint32_t instance count */
#define SM50_PACKED_INSTANCE_ORIGIN UINT32_MAX

/* a geometry pipeline's object threadgroup takes a warp of the draw's vertices, a thread each: as many whole input
   primitives as its payload holds, a SIMD group's threads at most, so that a mesh threadgroup of that many geometry
   shader invocations is full. the payload has four words, then the vertices' output registers, and nine words at its
   end (dxbc_converter_gs.cpp), SM50_GEOMETRY_PAYLOAD_SIZE bytes at most */
enum {
  SM50_GEOMETRY_PAYLOAD_SIZE = 16256,
  SM50_GEOMETRY_WARP_THREADS = 32,
};
struct SM50_GEOMETRY_WARP {
  uint32_t threads;    /* of an object threadgroup: the vertices it reads */
  uint32_t vertices;   /* how far on the next threadgroup starts */
  uint32_t primitives; /* whole primitives, one mesh threadgroup takes some of; none when not one fits */
};
/* the vertices of a D3D10_SB_PRIMITIVE: a point's, line's or triangle's own, twice that with adjacency, a patch's
   control points */
static inline uint32_t
SM50PrimitiveVertices(uint32_t primitive) {
  return primitive <= 3 ? primitive : primitive == 6 ? 4 : primitive == 7 ? 6 : primitive >= 8 && primitive < 40 ? primitive - 7 : 0;
}
/* for input primitives of `per_primitive` vertices, from a vertex shader with `registers` output registers */
static inline struct SM50_GEOMETRY_WARP
SM50GeometryWarp(uint32_t per_primitive, bool strip, uint32_t registers) {
  uint32_t room = (SM50_GEOMETRY_PAYLOAD_SIZE / 4 - 4 - 9) / (4 * (registers ? registers : 1));
  /* a strip's threads look for its cuts together, as one SIMD group. a list's have a SIMD group's primitives of up to
     six vertices, a triangle with adjacency's, and of a patch of more those that fit as many threads, which Metal
     limits */
  uint32_t most = SM50_GEOMETRY_WARP_THREADS * (strip ? 1 : per_primitive < 6 ? per_primitive : 6);
  uint32_t threads = room < most ? room : most;
  struct SM50_GEOMETRY_WARP warp = {0, 0, 0};
  if (threads < per_primitive)
    return warp;
  /* a strip's primitives share vertices, each starting one after the last. those of a triangle strip with adjacency
     start two after, and the threads read them primitive by primitive, as they do a list's */
  if (strip && per_primitive != 6) {
    warp.primitives = warp.vertices = threads - (per_primitive - 1);
    warp.threads = threads;
  } else {
    warp.primitives = threads / per_primitive;
    warp.threads = warp.primitives * per_primitive;
    warp.vertices = strip ? warp.primitives * 2 : warp.threads;
  }
  return warp;
}
/* the bytes of the payload of a geometry pipeline of lists or strips of `primitive` (D3D10_SB_PRIMITIVE), its
   payload_memory_length: room for its warp's vertices, rounded up to 16 bytes as Metal Shader Converter pads its
   payload, which also keeps the 64-bit words at its end aligned */
static inline uint32_t
SM50GeometryPayloadSize(uint32_t primitive, bool strip, uint32_t registers) {
  uint32_t vertices = SM50PrimitiveVertices(primitive);
  uint32_t threads = SM50GeometryWarp(vertices ? vertices : 1, strip, registers).threads;
  return ((4 + threads * 4 * registers + 9) * 4 + 15) & ~15u;
}

/* the geometry shader invocations each mesh threadgroup of a geometry pipeline runs, one a thread, from the shader's
   MeshInvocations: a conservative pipeline's and one that streams output run one each, as a mesh threadgroup after a
   tessellator does (its threads are the domain stage's). a draw's mesh threadgroups have this many threads, and the
   object stage starts one for each of that many of its primitives (rounded up), for each instance */
static inline uint32_t
SM50GeometryMeshInvocations(uint32_t mesh_invocations, bool conservative, bool stream_output) {
  return conservative || stream_output || !mesh_invocations ? 1 : mesh_invocations;
}

/* the 64-bit counts a draw's shaders add to at SM50_BINDING_INDEX_PIPELINE_STATISTICS, in its words' order: a pixel
   shader's invocations; a geometry shader's invocations, its primitives, those it rasterizes, and the input primitives
   it takes, which the rasterizer counted in their place */
enum SM50_PIPELINE_STATISTIC : uint32_t {
  SM50_STATISTIC_PIXELS = 0,
  SM50_STATISTIC_GS_INVOCATIONS = 3,
  SM50_STATISTIC_GS_PRIMITIVES,
  SM50_STATISTIC_RASTERIZED,
  SM50_STATISTIC_GS_INPUTS,
  SM50_STATISTIC_COUNT,
};

enum SM50_TRIANGLE_BIAS : uint8_t {
  SM50_TRIANGLE_BIAS_NATIVE,
  SM50_TRIANGLE_BIAS_PIXEL,    /* without a depth attachment only the pixel shader reads the bias */
  SM50_TRIANGLE_BIAS_POSITION, /* with depth clip off, move clip z and keep Metal's viewport clamp */
};

struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  bool strip_topology;
  /* whether an index cuts a strip, and which, with an index buffer view only (D3D12's IBStripCutValue; D3D11 always
     cuts at its format's all-ones) */
  bool strip_cut;
  uint32_t strip_cut_index;
  /* without a geometry shader: the input primitive (D3D10_SB_PRIMITIVE), with its adjacency, and whether the mesh
     stage passes the vertex shader's primitives on to the rasterizer, less their adjacent vertices and the
     primitives their cull distances discard. otherwise the pipeline only streams output */
  uint32_t input_primitive;
  bool pass_through;
  /* the geometry shader adds to the draw's statistics (SM50_PIPELINE_STATISTIC) */
  bool pipeline_statistics;
  /* as SM50_SHADER_GS_PASS_THROUGH_DATA's */
  bool clip_distance_varyings;
  bool cull_distance_varyings;
  /* the lines passed on are quadrilaterals (D3D11.3 3.4.5): two counterclockwise triangles, which the pipeline
     draws with no culling, no depth bias, solid fill and counterclockwise front faces, as lines are drawn */
  bool quad_lines;
  /* lines, or the edges of triangles the pipeline draws as wireframe, rasterize by the diamond rule (D3D11.3 3.4.3):
     diamond_lines quadrilaterals, which the pipeline draws as quad_lines' are, the viewports at
     SM50_BINDING_INDEX_VIEWPORTS, their triangles' edges with the depth bias there */
  bool diamond_lines;
  /* the triangles passed on take the depth bias at SM50_BINDING_INDEX_VIEWPORTS (D3D11.3 15.10, 16.3.1) */
  enum SM50_TRIANGLE_BIAS depth_bias;
  /* the pixel shader reads barycentrics, which quadrilaterals and conservative triangles pass on as
     SM50_BARYCENTRIC_ROWS */
  bool barycentrics;
  /* passing triangles through, conservative rasterization: each is one Metal triangle around it, its attributes
     extrapolated as the pixel shader interpolates them (MTL_PIXEL_SHADER_REFLECTION's FlatInputs,
     NoPerspectiveInputs), and it gives the pixel shader the polygon to test pixels against. the viewports are at
     SM50_BINDING_INDEX_VIEWPORTS */
  bool conservative;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  /* passing a list of triangles through (pass_through): the vertex shader runs in a mesh function alone, with no
     object stage, a mesh threadgroup of the warp's threads (SM50GeometryWarp) running its vertices and passing on its
     triangles, those its cull distances cull left out. the draw binds what the object stage would read to the mesh
     stage, and launches the warps as mesh threadgroups (SM50CompileGeometryPipelineVertex makes it) */
  bool mesh_only;
  /* passing triangles through, conservative, a pipeline of one raster sample: each triangle is the polygon of the
     pixels whose squares it touches, the triangle as clipped grown by the square (conservative_triangle), a fan of
     SM50_CONSERVATIVE_HULL_POINTS - 2 Metal triangles. Metal rasterizes a pixel at its center, so what it covers is
     what D3D does and the pixel shader tests nothing (SM50_SHADER_PSO_PIXEL_SHADER_DATA's conservative_hull) */
  bool conservative_hull;
  /* with conservative_hull: the pixel shader tests pixels against the polygon, for SV_InnerCoverage or a forced
     sample count's coverage (SM50_SHADER_PSO_PIXEL_SHADER_DATA's forced_samples), so the hull's points pass it on too
     (SM50_CONSERVATIVE_VARYINGS), which they otherwise leave out */
  bool conservative_inner;
};

struct SM50_SHADER_PSO_TESSELLATOR_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t max_potential_tess_factor;
  /* the domain shader's MeshVertexSize: a workload whose vertices are too large for a mesh is made by several mesh
     threadgroups */
  uint32_t mesh_vertex_size;
  /* a geometry shader after the domain shader, or 0: the mesh stage then runs both, in a mesh threadgroup for each
     primitive a workload may have and each geometry instance; so it does with stream output (its
     SM50_SHADER_STREAM_OUTPUT_DATA, which the hull stage takes too) and none, through a geometry shader that passes
     each primitive on. an object threadgroup starts at most
     `max_mesh_threadgroups` of them, which lowers the factor (MTLRenderPipelineState's
     maxTotalThreadgroupsPerMeshGrid); 0 when the device tells none, and one grid has them all */
  uint32_t max_mesh_threadgroups;
  sm50_shader_t geometry;
  /* conservative rasterization of the triangles the tessellator outputs, as SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's:
     every mesh threadgroup makes a piece of its workload's (tessellation_pieces) */
  bool conservative;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool barycentrics;
  bool draw_origin;
};

/* the libraries whose functions a library's shader may call: those of its state object */
struct SM50_SHADER_LIBRARIES_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  const sm50_shader_t *libraries;
  uint32_t count;
};

/* a pixel shader specialized on a root signature's 32-bit constants (the runtime's RootConstants): the constants of root
 * parameter `parameter`, `count` dwords, read from `values` instead of the root arguments, which the optimizer then
 * folds into the shader. The pipeline draws with it only while the root arguments hold these values */
struct SM50_SHADER_ROOT_CONSTANTS_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t parameter;
  uint32_t count;
  const uint32_t *values;
};

struct SM50_SHADER_ROOT_SIGNATURE_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  const void* bytecode;
  size_t bytecode_length;
  /* of a ray tracing shader's local root signature: the GPU address of its static samplers, each four qwords as in
   * the buffer at SM50_BINDING_INDEX_STATIC_SAMPLERS */
  uint64_t static_samplers;
};

AIRCONV_API int SM50Initialize(
  const void *pBytecode, size_t BytecodeSize, sm50_shader_t *ppShader,
  struct MTL_SHADER_REFLECTION *pRefl, sm50_error_t *ppError
);
AIRCONV_API void SM50Destroy(sm50_shader_t pShader);
enum SM50_COMPILE_RESULT { SM50_COMPILE_SUCCESS, SM50_COMPILE_FAILED, SM50_COMPILE_UNRESOLVED };
AIRCONV_API int SM50Compile(
  sm50_shader_t pShader, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);
AIRCONV_API void SM50GetCompiledBitcode(
  sm50_bitcode_t pBitcode, struct SM50_COMPILED_BITCODE *pData
);
AIRCONV_API void SM50DestroyBitcode(sm50_bitcode_t pBitcode);
AIRCONV_API size_t SM50GetErrorMessage(sm50_error_t pError, char *pBuffer, size_t BufferSize);
AIRCONV_API void SM50FreeError(sm50_error_t pError);

AIRCONV_API int SM50CompileTessellationPipelineHull(
  sm50_shader_t pVertexShader, sm50_shader_t pHullShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pHullShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);
AIRCONV_API int SM50CompileTessellationPipelineDomain(
  sm50_shader_t pHullShader, sm50_shader_t pDomainShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pDomainShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);

AIRCONV_API int SM50CompileGeometryPipelineVertex(
  sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pVertexShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);
AIRCONV_API int SM50CompileGeometryPipelineGeometry(
  sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pGeometryShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);

AIRCONV_API void SM50GetArgumentsInfo(
  sm50_shader_t pShader, struct MTL_SM50_SHADER_ARGUMENT *pConstantBuffers,
  struct MTL_SM50_SHADER_ARGUMENT *pArguments
);

/* the ray tracing shader `Index` of a DXIL library and its function's name, as much as fits with its terminator;
   0 past the last one */
AIRCONV_API int SM50GetRayShader(
  sm50_shader_t pShader, uint32_t Index, char *pName, size_t NameSize, struct SM50_RAY_SHADER_INFO *pInfo
);

/* a dispatcher of a ray tracing pipeline, as the Metal function its runtime calls by name: a switch of direct calls
   of its shaders, by their slots. with `Table`, another slot is called through the pipeline's function table, and is
   nothing otherwise */
AIRCONV_API int SM50CompileRayDispatcher(
    enum SM50_RAY_DISPATCHER Dispatcher, const struct SM50_RAY_DISPATCHED_SHADER *pShaders, uint32_t ShaderCount,
    uint32_t Table, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);

#ifdef __cplusplus
};

inline std::string SM50GetErrorMessageString(sm50_error_t pError) {
  std::string str;
  str.resize(256);
  auto size = SM50GetErrorMessage(pError, str.data(), str.size());
  str.resize(size);
  return str;
};

#endif

#endif
