#include "metallib_writer.hpp"
#include "llvm/TargetParser/Triple.h"
#include "air_bitcode/air_bitcode_writer.hpp"
#include "llvm/IR/Constants.h"
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include "llvm/Support/SHA256.h"
#endif

using namespace llvm;

namespace mullion::metallib {

template <typename T> std::string_view value(const T &value) {
  return std::string_view((const char *)(&value), sizeof(T));
};

struct InputAttribute {
  uint8_t attribute;
  std::string name;
  uint8_t type;
  // TODO: extend patch/control point here
};

llvm::Error MetallibWriter::Write(llvm::Module &module, raw_ostream &OS) {

  auto read_number = [](const MDOperand &operand, uint16_t &out) {
    auto *constant = mdconst::dyn_extract_or_null<ConstantInt>(operand.get());
    if (!constant || constant->getValue().getActiveBits() > 16)
      return false;
    out = uint16_t(constant->getZExtValue());
    return true;
  };
  uint16_t air_major = 0, air_minor = 0, language_major = 0, language_minor = 0;
  auto tuple = [&](StringRef name) -> MDTuple * {
    auto *node = module.getNamedMetadata(name);
    return node && node->getNumOperands() == 1 ? dyn_cast<MDTuple>(node->getOperand(0)) : nullptr;
  };
  auto *air_tuple = tuple("air.version");
  auto *language_tuple = tuple("air.language_version");
  auto language = language_tuple && language_tuple->getNumOperands() >= 3
                      ? dyn_cast_or_null<MDString>(language_tuple->getOperand(0).get())
                      : nullptr;
  if (!air_tuple || air_tuple->getNumOperands() < 2 || !read_number(air_tuple->getOperand(0), air_major) ||
      !read_number(air_tuple->getOperand(1), air_minor) || !language || language->getString() != "Metal" ||
      !read_number(language_tuple->getOperand(1), language_major) ||
      !read_number(language_tuple->getOperand(2), language_minor))
    return createStringError(inconvertibleErrorCode(), "the module has no valid air.version and air.language_version");

  SmallVector<char, 0> public_metadata;
  SmallVector<char, 0> private_metadata;
  SmallVector<char, 0> function_def;

  uint32_t fn_count = 0;

  // AIR as Metal reads it: LLVM 15's bitcode, with typed pointers. the functions are named by the hash taken below
  auto written = mullion::air::bitcode::WriteAIRBitcode(module);
  if (!written)
    return written.takeError();
  auto &bitcode = *written;

#ifdef __APPLE__
  std::array<uint8_t, 32> hash;
  CC_SHA256(bitcode.data(), (CC_LONG)bitcode.size(), hash.data());
#else
  auto hash = SHA256::hash(ArrayRef<uint8_t>((const uint8_t *)bitcode.data(), bitcode.size()));
#endif

  raw_svector_ostream public_metadata_stream(public_metadata);
  raw_svector_ostream private_metadata_stream(private_metadata);

  {
    raw_svector_ostream function_def_stream(function_def);
    constexpr std::pair<const char *, FunctionType> stages[] = {
        {"air.vertex", FunctionType::Vertex},   {"air.fragment", FunctionType::Fragment},
        {"air.kernel", FunctionType::Kernel},   {"air.visible", FunctionType::Visible},
        {"air.object", FunctionType::Object},   {"air.mesh", FunctionType::Mesh},
    };
    for (auto [list, type] : stages) {
      auto fns = module.getNamedMetadata(list);
      if (!fns)
        continue;
      for (auto fn : fns->operands()) {
        fn_count++;
        auto func = dyn_cast<Function>(dyn_cast<ConstantAsMetadata>(fn->getOperand(0).get())->getValue());
        auto name = func->getName();
        function_def_stream << "NAME" << value((uint16_t)(name.size() + 1)) << name << '\0'
                            << value(MTLB_TYPE_TAG{.type = type}) << value(MTLB_HASH_TAG{.hash = hash})
                            << value(MTLB_MDSZ_TAG{.bitcodeSize = bitcode.size()})
                            << value(MTLB_OFFT_TAG{
                                   .PublicMetadataOffset = public_metadata_stream.tell(),
                                   .PrivateMetadataOffset = private_metadata_stream.tell(),
                                   .BitcodeOffset = 0,
                               })
                            << value(MTLB_VERS_TAG{
                                   .airVersionMajor = air_major,
                                   .airVersionMinor = air_minor,
                                   .languageVersionMajor = language_major,
                                   .languageVersionMinor = language_minor,
                               });
        if (type == FunctionType::Vertex && fn->getNumOperands() > 3) {
          // !{"air.patch", domain}, and the control points, if any: !"air.patch_control_point", i32 count
          if (auto *patch = dyn_cast<MDTuple>(fn->getOperand(3).get());
              patch && (patch->getNumOperands() == 2 || patch->getNumOperands() == 4)) {
            auto *tag = dyn_cast<MDString>(patch->getOperand(0).get());
            auto *domain = dyn_cast<MDString>(patch->getOperand(1).get());
            if (tag && tag->getString() == "air.patch" && domain) {
              uint8_t points =
                  patch->getNumOperands() == 4 ? mdconst::extract<ConstantInt>(patch->getOperand(3))->getZExtValue() : 0;
              function_def_stream << value(MTLB_TESS_TAG{
                  .patchType = uint8_t(domain->getString() == "triangle" ? 1 : 2), .controlPointCount = points
              });
            }
          }
        }
        function_def_stream << "ENDT";

        if (type == FunctionType::Vertex) {
          auto inputs = dyn_cast<MDTuple>(fn->getOperand(2).get());
          std::vector<InputAttribute> attributes;
          for (auto &input : inputs->operands()) {
            auto inputElement = dyn_cast<MDTuple>(input.get());
            if (dyn_cast<MDString>(inputElement->getOperand(1))->getString() == "air.vertex_input") {
              uint32_t location =
                  dyn_cast<ConstantInt>(dyn_cast<ConstantAsMetadata>(inputElement->getOperand(3))->getValue())
                      ->getValue()
                      .getZExtValue();
              auto typeName = dyn_cast<MDString>(inputElement->getOperand(6))->getString();
              auto argName = dyn_cast<MDString>(inputElement->getOperand(8))->getString();
              attributes.push_back(InputAttribute{
                  .attribute = (uint8_t)location,
                  .name = argName.str(),
                  .type = (uint8_t)(typeName == "float4" ? 0x06 : typeName == "uint4" ? 0x24 : 0x20),
              });
            }
          }
          SmallVector<char, 0> fn_public_metadata;
          raw_svector_ostream fn_public_metadata_stream(fn_public_metadata);
          if (!attributes.empty()) {
            // if no vertex attributes, then don't emit VATY, otherwise PSO doesn't compile
            fn_public_metadata_stream << value(MTLBFourCC::VertexAttribute);
            auto lenOffset = fn_public_metadata_stream.tell();
            fn_public_metadata_stream << value((uint16_t)0) << value((uint16_t)attributes.size());
            for (auto &vattr : attributes) {
              fn_public_metadata_stream << vattr.name << '\0'
                                        << value(MTLB_VATY{.attribute = vattr.attribute, .__ = 0, .usage = 0, .active = 1});
            }
            *(uint16_t *)(&fn_public_metadata[lenOffset]) = fn_public_metadata_stream.tell() - lenOffset - 2;
            fn_public_metadata_stream << value(MTLBFourCC::VertexAttributeType)
                                      << value((uint16_t)(2 + attributes.size())) << value((uint16_t)attributes.size());
            for (auto &vattr : attributes)
              fn_public_metadata_stream << value(vattr.type);
          }
          fn_public_metadata_stream << "ENDT";
          public_metadata_stream << value((uint32_t)fn_public_metadata.size()) << fn_public_metadata;
        } else {
          public_metadata_stream << value(uint32_t(4)) << "ENDT";
        }
        private_metadata_stream << value(uint32_t(4)) << "ENDT";
      }
    }
  }

  MTLBHeader header;
  header.Magic = MTLB_Magic;
  header.FileSize =
    sizeof(MTLBHeader) + sizeof(uint32_t) /* fn count */ +
    sizeof(uint32_t) /* constant: function list size */ + function_def.size() +
    sizeof(MTLBFourCC::EndTag) /* extended header*/
    + public_metadata.size() + private_metadata.size() + bitcode.size();
  header.FunctionListOffset = sizeof(MTLBHeader);
  header.FunctionListSize = function_def.size() + 4;
  header.PublicMetadataOffset =
    header.FunctionListOffset + header.FunctionListSize +
    sizeof(uint32_t) // extra room for function count
    + sizeof(MTLBFourCC::EndTag);
  header.PublicMetadataSize = public_metadata.size();
  header.PrivateMetadataOffset =
    header.PublicMetadataOffset + header.PublicMetadataSize;
  header.PrivateMetadataSize = private_metadata.size();
  header.BitcodeOffset =
    header.PrivateMetadataOffset + header.PrivateMetadataSize;
  header.BitcodeSize = bitcode.size();

  header.Type = FileType::MTLBType_Executable; // executable
  header.Platform = Platform::MTLBPlatform_macOS;
  header.VersionMajor = 2;
  header.VersionMinor = 7;
  header.OS = OS::MTLBOS_macOS;
  // the macOS the module is for, as its target triple names it: Apple's metallib writes the triple's
  // (MetalLibObjectWriter::writeHeader, Triple::getOSVersion), which Metal 4's AIR has as 26.0
  auto os = Triple(module.getTargetTriple()).getOSVersion();
  header.OSVersionMajor = os.getMajor();
  header.OSVersionMinor = os.getMinor().value_or(0);

  // write to stream
  OS << value(header);
  OS << value(fn_count);
  OS << value((uint32_t)header.FunctionListSize);
  OS << function_def;
  OS.write("ENDT", 4); // extend header
  OS << public_metadata;
  OS << private_metadata;
  OS << bitcode;
  return llvm::Error::success();
}

} // namespace mullion::metallib