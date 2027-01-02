#include "airconv_context.hpp"
#include "airconv_public.h"
#include "metallib_writer.hpp"
#include "llvm/Bitcode/BitcodeReader.h"
#include "air_bitcode/air_bitcode_writer.hpp"
#include "air_typed.hpp"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/DiagnosticPrinter.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Passes/OptimizationLevel.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/WithColor.h"
#include "transforms/waiting_loops.hpp"
#include <optional>
#include <system_error>

#include "dxbc_converter.hpp"

using namespace llvm;

static cl::opt<std::string>
  InputFilename(cl::Positional, cl::desc("<input dxbc>"), cl::init("-"));

static cl::opt<std::string> OutputFilename(
  "o", cl::desc("Override output filename"), cl::value_desc("filename")
);

static cl::opt<std::string>
  HullBeforeDomain("hull-before-domain", cl::desc("Compile domain shader with supplied hull shader"));

static cl::opt<std::string>
  VertexBeforeHull("vertex-before-hull", cl::desc("Compile hull shader with supplied vertex shader"));

static cl::opt<std::string>
  HullAfterVertex("hull-after-vertex", cl::desc("Compile vertex shader with supplied hull shader"));

static cl::opt<std::string>
  VertexBeforeGeometry("vertex-before-geometry", cl::desc("Compile geometry shader with supplied vertex shader"));

static cl::opt<std::string>
  GeometryAfterVertex("geometry-after-vertex", cl::desc("Compile vertex shader with supplied geometry shader"));

static cl::opt<std::string> RootSignature(
  "root-signature", cl::desc("Bind resources as a serialized D3D12 root signature does (D3D12SerializeRootSignature)")
);

static cl::opt<bool> NoCustomBorder(
  "no-custom-border", cl::init(false),
  cl::desc("Leave out custom border colors, as a pipeline made before any sampler has one does")
);

static cl::opt<unsigned> TessellatorVertexSize(
  "tessellator-vertex-size", cl::init(0),
  cl::desc("Convert a tessellation pipeline's stage as a pipeline of a domain shader of vertices this large does, "
           "without a geometry shader (SM50_SHADER_PSO_TESSELLATOR_DATA)")
);

static cl::opt<bool>
  EmitLLVM("S", cl::init(false), cl::desc("Write output as LLVM assembly"));

static cl::opt<bool>
  EmitMetallib("A", cl::init(false), cl::desc("Write output as .metallib"));

static cl::opt<bool>
  OptLevelO0("O0", cl::desc("Optimization level 0. Similar to clang -O0. "));

static cl::opt<bool>
  OptLevelO1("O1", cl::desc("Optimization level 1. Similar to clang -O1. "));

static cl::opt<bool>
  OptLevelO2("O2", cl::desc("Optimization level 2. Similar to clang -O2. "));

cl::list<std::string> f("f", cl::Prefix, cl::Hidden);

namespace {

struct LLVMDisDiagnosticHandler : public DiagnosticHandler {
  char *Prefix;
  LLVMDisDiagnosticHandler(char *PrefixPtr) : Prefix(PrefixPtr) {}
};
} // namespace

namespace mullion::dxbc {
llvm::Error convertDXBC(
  sm50_shader_t pShader, const char *name, llvm::LLVMContext &context,
  llvm::Module &module, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs, bool loops_may_wait
);
}

static ExitOnError ExitOnErr;

static std::optional<int>
Convert(char **argv, bool loops_may_wait) {
  LLVMContext Context;
  Context.setDiagnosticHandler(
    std::make_unique<LLVMDisDiagnosticHandler>(argv[0])
  );
  // what the converter means by its pointers (air_typed.hpp), while this context is used
  mullion::air::typed::Scope typed_scope(Context);

  // bool FastMath = true;
  // for (StringRef Flag : f) {
  //   if (Flag == "no-fast-math") {
  //     FastMath = false;
  //   }
  // }

  if (OutputFilename.empty()) { // Unspecified output, infer it.
    if (InputFilename == "-") {
      OutputFilename = "-";
    } else {
      StringRef IFN = InputFilename;
      OutputFilename = (IFN.ends_with(".cso")    ? IFN.drop_back(4)
                        : IFN.ends_with(".fxc")  ? IFN.drop_back(4)
                        : IFN.ends_with(".obj")  ? IFN.drop_back(4)
                        : IFN.ends_with(".o")    ? IFN.drop_back(2)
                        : IFN.ends_with(".dxbc") ? IFN.drop_back(5)
                                                : IFN)
                         .str();
      OutputFilename += EmitMetallib ? ".metallib" : EmitLLVM ? ".ll" : ".air";
    }
  }

  // a retry still needs the original input, including standard input
  static ErrorOr<std::unique_ptr<MemoryBuffer>> FileOrErr =
    MemoryBuffer::getFileOrSTDIN(InputFilename, /*IsText=*/false);
  if (std::error_code EC = FileOrErr.getError()) {
    SMDiagnostic(
      InputFilename, SourceMgr::DK_Error,
      "Could not open input file: " + EC.message()
    )
      .print(argv[0], errs());
    return 1;
  }
  auto MemRef = FileOrErr->get()->getMemBufferRef();

  if (EmitLLVM && !MemRef.getBuffer().starts_with("DXBC")) {
    std::error_code EC;
    ToolOutputFile Out(OutputFilename, EC, sys::fs::OF_TextWithCRLF);
    if (EC) {
      errs() << EC.message() << '\n';
      return 1;
    }
    auto bytes = MemRef.getBuffer();
    unsigned libraries = 0;
    for (size_t at = bytes.find("MTLB"); at != StringRef::npos; at = bytes.find("MTLB", at)) {
      mullion::metallib::MTLBHeader header;
      if (bytes.size() - at < sizeof(header)) {
        errs() << "Truncated Metal library header at " << at << '\n';
        return 1;
      }
      memcpy(&header, bytes.data() + at, sizeof(header));
      if (header.FileSize > bytes.size() - at || header.FileSize < sizeof(header) ||
          header.BitcodeOffset > header.FileSize || header.BitcodeSize > header.FileSize - header.BitcodeOffset) {
        errs() << "Invalid Metal library bounds at " << at << '\n';
        return 1;
      }
      auto bitcode = bytes.substr(at + header.BitcodeOffset, header.BitcodeSize);
      auto module = ExitOnErr(parseBitcodeFile(MemoryBufferRef(bitcode, InputFilename), Context));
      module->print(Out.os(), nullptr);
      libraries++;
      at += header.FileSize;
    }
    if (!libraries) {
      errs() << "No Metal libraries in input\n";
      return 1;
    }
    Out.keep();
    return 0;
  }

  Module M("default", Context);
  mullion::initializeModule(M);

  auto initialize = [](MemoryBufferRef bytes) {
    sm50_shader_t shader;
    sm50_error_t err;
    if (SM50Initialize(bytes.getBufferStart(), bytes.getBufferSize(), &shader, nullptr, &err)) {
      errs() << SM50GetErrorMessageString(err) << '\n';
      exit(1);
    }
    return shader;
  };
  auto sm50 = initialize(MemRef);

  SM50_SHADER_COMMON_DATA data;
  data.flags = NoCustomBorder ? SM50_SHADER_FLAG_NO_CUSTOM_BORDER : SM50_SHADER_FLAG{};
  data.simd_width = 0; // no device to ask; a vertex shader's wave has no lane count here
  data.next = 0;
  data.type = SM50_SHADER_COMMON;
  SM50_SHADER_PSO_TESSELLATOR_DATA tessellator{};
  if (TessellatorVertexSize) {
    tessellator.type = SM50_SHADER_PSO_TESSELLATOR;
    tessellator.max_potential_tess_factor = 64;
    tessellator.mesh_vertex_size = TessellatorVertexSize;
    data.next = &tessellator;
  }

  std::unique_ptr<MemoryBuffer> RootSignatureBuffer;
  SM50_SHADER_ROOT_SIGNATURE_DATA rootsig{};
  if (!RootSignature.getValue().empty()) {
    auto FileOrErr = MemoryBuffer::getFile(RootSignature, /*IsText=*/false);
    if (std::error_code EC = FileOrErr.getError()) {
      SMDiagnostic(RootSignature, SourceMgr::DK_Error, "Could not open root signature: " + EC.message())
        .print(argv[0], errs());
      return 1;
    }
    RootSignatureBuffer = std::move(*FileOrErr);
    rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
    rootsig.bytecode = RootSignatureBuffer->getBufferStart();
    rootsig.bytecode_length = RootSignatureBuffer->getBufferSize();
    data.next = &rootsig;
  }

  // the stage a pipeline puts beside the converted one
  auto beside = [&](const cl::opt<std::string> &path) {
    auto file = MemoryBuffer::getFile(path, /*IsText=*/false);
    if (std::error_code EC = file.getError()) {
      SMDiagnostic(path, SourceMgr::DK_Error, "Could not open input file: " + EC.message()).print(argv[0], errs());
      exit(1);
    }
    return reinterpret_cast<mullion::dxbc::SM50ShaderInternal *>(initialize((*file)->getMemBufferRef()));
  };
  auto shader = reinterpret_cast<mullion::dxbc::SM50ShaderInternal *>(sm50);
  auto args = reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&data);
  auto convert = [&]() -> Error {
    using namespace mullion::dxbc;
    if (!HullBeforeDomain.empty())
      return convert_dxbc_tesselator_domain_shader(shader, "shader_main", beside(HullBeforeDomain), Context, M, args);
    if (!VertexBeforeHull.empty())
      return convert_dxbc_vertex_hull_shader(beside(VertexBeforeHull), shader, "shader_main", Context, M, args);
    if (!HullAfterVertex.empty())
      return convert_dxbc_vertex_hull_shader(shader, beside(HullAfterVertex), "shader_main", Context, M, args);
    if (!VertexBeforeGeometry.empty())
      return convert_dxbc_geometry_shader(shader, "shader_main", beside(VertexBeforeGeometry), Context, M, args);
    if (!GeometryAfterVertex.empty())
      return convert_dxbc_vertex_for_geometry_shader(shader, "shader_main", beside(GeometryAfterVertex), Context, M, args);
    return convertDXBC(sm50, "shader_main", Context, M, args, loops_may_wait);
  };
  if (auto err = convert()) {
    errs() << toString(std::move(err)) << '\n';
    return 1;
  }

  SM50Destroy(sm50);

  if (OptLevelO0) {
    // do nothing
  } else {
    if (!mullion::runOptimizationPasses(M, errs()))
      return 1;
    if (!loops_may_wait && any_of(M, [](auto &F) { return F.hasFnAttribute(air::kIfLoopsEnd); }))
      return std::nullopt;
  }

  mullion::linkMSAD(M);
  mullion::linkSamplePos(M);
  mullion::linkTessellation(M);

  std::error_code EC;
  std::unique_ptr<ToolOutputFile> Out(new ToolOutputFile(
    OutputFilename, EC,
    EmitLLVM ? sys::fs::OF_TextWithCRLF : sys::fs::OF_None
  ));
  if (EC) {
    errs() << EC.message() << '\n';
    return 1;
  }

  if (EmitLLVM) {
    M.print(Out->os(), nullptr, false);
  } else if (EmitMetallib) {
    if (auto err = mullion::metallib::MetallibWriter().Write(M, Out->os())) {
      errs() << toString(std::move(err)) << '\n';
      return 1;
    }
  } else {
    auto bitcode = mullion::air::bitcode::WriteAIRBitcode(M);
    if (!bitcode) {
      errs() << toString(bitcode.takeError()) << '\n';
      return 1;
    }
    Out->os() << *bitcode;
  }

  // Declare success.
  Out->keep();

  return 0;
}

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  ExitOnErr.setBanner(std::string(argv[0]) + ": error: ");
  cl::ParseCommandLineOptions(argc, argv, "DXBC to Metal AIR transpiler\n");
  auto done = Convert(argv, OptLevelO0);
  return done ? *done : *Convert(argv, true);
}
