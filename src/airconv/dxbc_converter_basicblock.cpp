#include "air_operations.hpp"
#include "air_signature.hpp"
#include "air_type.hpp"
#include "airconv_error.hpp"
#include "airconv_public.h"
#include "dxbc_converter.hpp"
#include "ftl.hpp"
#include "nt/air_builder.hpp"
#include "nt/dxbc_converter_base.hpp"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include <stack>

char mullion::UnsupportedFeature::ID;

namespace mullion::dxbc {

static pvalue
extend_to_vec4(context ctx, pvalue value) {
  auto ty = value->getType();
  if (!ty->isVectorTy())
    return ctx.builder.CreateVectorSplat(4, value);
  switch (llvm::cast<llvm::FixedVectorType>(ty)->getNumElements()) {
  case 4:
    return ctx.builder.CreateShuffleVector(value, {0, 1, 2, 3});
  case 3:
    return ctx.builder.CreateShuffleVector(value, {0, 1, 2, 2});
  case 2:
    return ctx.builder.CreateShuffleVector(value, {0, 1, 1, 1});
  case 1:
    return ctx.builder.CreateShuffleVector(value, {0, 0, 0, 0});
  }
  llvm_unreachable("unhandled vector width");
}

static pvalue
to_desired_type_from_int_vec4(context ctx, pvalue vec4, llvm::Type *desired, uint32_t mask) {
  assert(vec4->getType() == ctx.types._int4);
  auto masked = [mask](int i) { return (mask & (1 << i)) ? i : llvm::UndefMaskElem; };
  auto floats = [&] { return ctx.builder.CreateBitCast(vec4, ctx.types._float4); };
  if (desired == ctx.types._int4)
    return ctx.builder.CreateShuffleVector(vec4, {masked(0), masked(1), masked(2), masked(3)});
  if (desired == ctx.types._float4)
    return ctx.builder.CreateShuffleVector(floats(), {masked(0), masked(1), masked(2), masked(3)});
  if (desired == ctx.types._int3)
    return ctx.builder.CreateShuffleVector(vec4, {masked(0), masked(1), masked(2)});
  if (desired == ctx.types._float3)
    return ctx.builder.CreateShuffleVector(
        ctx.builder.CreateShuffleVector(floats(), {masked(0), masked(1), masked(2), masked(3)}),
        {masked(0), masked(1), masked(2)}
    );
  if (desired == ctx.types._int2)
    return ctx.builder.CreateShuffleVector(vec4, {masked(0), masked(1)});
  if (desired == ctx.types._float2)
    return ctx.builder.CreateShuffleVector(
        ctx.builder.CreateShuffleVector(floats(), {masked(0), masked(1), masked(2), masked(3)}), {masked(0), masked(1)}
    );
  if (desired == ctx.types._int)
    return ctx.builder.CreateExtractElement(vec4, (uint64_t)__builtin_ctz(mask));
  if (desired == ctx.types._float)
    return ctx.builder.CreateExtractElement(floats(), (uint64_t)__builtin_ctz(mask));
  llvm_unreachable("unhandled vec4");
}

static pvalue
load_from_array_at(context ctx, llvm::ArrayType *array_ty, llvm::Value *array, pvalue index) {
  auto ptr = ctx.builder.CreateGEP(
      array_ty, array, {ctx.builder.getInt32(0), index}, "", llvm::isa<llvm::ConstantInt>(index)
  );
  return ctx.builder.CreateLoad(array_ty->getElementType(), ptr);
}

static pvalue
load_from_vec4_array_masked(context ctx, llvm::ArrayType *array_type, llvm::Value *array, pvalue index, uint32_t mask) {
  if (mask == 0b1111)
    return load_from_array_at(ctx, array_type, array, index);
  auto vec4_type = array_type->getArrayElementType();
  auto ele_type = llvm::cast<llvm::VectorType>(vec4_type)->getElementType();
  pvalue value = llvm::ConstantAggregateZero::get(vec4_type);
  for (unsigned i = 0; i < 4; i++) {
    if ((mask & (1 << i)) == 0)
      continue;
    auto component_ptr =
        ctx.builder.CreateGEP(array_type, array, {ctx.builder.getInt32(0), index, ctx.builder.getInt32(i)});
    value = ctx.builder.CreateInsertElement(value, ctx.builder.CreateLoad(ele_type, component_ptr), uint64_t(i));
  }
  return value;
}

void
store_at_vec4_array_masked(
    context ctx, llvm::ArrayType *array_type, llvm::Value *array, pvalue index, pvalue maybe_vec4, uint32_t mask
) {
  auto vec4 = extend_to_vec4(ctx, maybe_vec4);
  if (mask == 0b1111) {
    ctx.builder.CreateStore(vec4, ctx.builder.CreateInBoundsGEP(array_type, array, {ctx.builder.getInt32(0), index}));
    return;
  }
  for (unsigned i = 0; i < 4; i++) {
    if ((mask & (1 << i)) == 0)
      continue;
    auto component_ptr = ctx.builder.CreateGEP(array_type, array, {ctx.builder.getInt32(0), index, ctx.builder.getInt32(i)});
    ctx.builder.CreateStore(ctx.builder.CreateExtractElement(vec4, i), component_ptr);
  }
}

IREffect
init_input_reg(uint32_t with_fnarg_at, uint32_t to_reg, uint32_t mask, bool fix_w_component, uint32_t sample_index_at) {
  return [=](context ctx) {
    pvalue arg = ctx.function->getArg(with_fnarg_at);
    auto const_index = llvm::ConstantInt::get(ctx.llvm, llvm::APInt{32, to_reg, false});
    if (arg->getType()->getScalarType()->isIntegerTy()) {
      // front_facing is the one bool; every other integer input is 32-bit
      if (arg->getType()->getScalarType() == ctx.types._bool)
        arg = ctx.builder.CreateSExt(arg, ctx.types._int);
      store_at_vec4_array_masked(ctx, ctx.resource.input.type_int4, ctx.resource.input.ptr_int4, const_index, arg, mask);
      return;
    }
    if (~sample_index_at) {
      // Metal's position is the pixel center. x, y, z and 1/w are all affine in screen space, so one step along
      // each derivative moves the whole position to the sample
      auto offset = ctx.air.CreateRasterizerSamplePos(ctx.function->getArg(sample_index_at));
      auto ddx = ctx.air.CreateDerivative(arg, false), ddy = ctx.air.CreateDerivative(arg, true);
      auto step = [&](pvalue d, uint64_t i) {
        return ctx.builder.CreateFMul(d, ctx.builder.CreateVectorSplat(4, ctx.builder.CreateExtractElement(offset, i)));
      };
      arg = ctx.builder.CreateFAdd(arg, ctx.builder.CreateFAdd(step(ddx, 0), step(ddy, 1)));
    }
    if (fix_w_component && isa<llvm::FixedVectorType>(arg->getType()) &&
        cast<llvm::FixedVectorType>(arg->getType())->getNumElements() == 4) {
      auto w_component = ctx.builder.CreateExtractElement(arg, 3);
      auto rcp_w = ctx.builder.CreateFDiv(llvm::ConstantFP::get(ctx.types._float, 1), w_component);
      arg = ctx.builder.CreateInsertElement(arg, rcp_w, 3);
    }
    store_at_vec4_array_masked(ctx, ctx.resource.input.type_float4, ctx.resource.input.ptr_float4, const_index, arg, mask);
  };
}

IREffect
init_input_reg_at_vertex(uint32_t with_fnarg_at, uint32_t to_reg, uint32_t mask, bool integer) {
  return [=](context ctx) {
    auto value = ctx.air.CreateGetVertexValue(
        ctx.function->getArg(with_fnarg_at), integer ? ctx.types._int : ctx.types._float, ctx.builder.getInt32(0)
    );
    store_at_vec4_array_masked(
        ctx, integer ? ctx.resource.input.type_int4 : ctx.resource.input.type_float4,
        integer ? ctx.resource.input.ptr_int4 : ctx.resource.input.ptr_float4, ctx.builder.getInt32(to_reg), value, mask
    );
  };
}

llvm::Value *
barycentrics_descriptor::At(llvm::IRBuilder<> &ir, llvm::Value *offset) const {
  auto along = [&](unsigned i) { return ir.CreateVectorSplat(3, ir.CreateExtractElement(offset, i)); };
  auto at = offset ? ir.CreateFAdd(center, ir.CreateFAdd(ir.CreateFMul(ddx, along(0)), ir.CreateFMul(ddy, along(1))))
                   : center;
  if (!perspective)
    return at;
  // perspective-correct coordinates sum to 1, which takes 1/w back out
  auto sum = ir.CreateFAdd(
      ir.CreateFAdd(ir.CreateExtractElement(at, uint64_t(0)), ir.CreateExtractElement(at, 1)), ir.CreateExtractElement(at, 2)
  );
  return ir.CreateFDiv(at, ir.CreateVectorSplat(3, sum));
}

IREffect
init_input_reg_with_interpolation(
    uint32_t with_fnarg_at, uint32_t to_reg, uint32_t mask, air::Interpolation interpolation, uint32_t sampleidx_at
) {
  return [=](context ctx) {
    pvalue interpolant = ctx.function->getArg(with_fnarg_at);
    auto const_index = llvm::ConstantInt::get(ctx.llvm, llvm::APInt{32, to_reg, false});
    pvalue interpolated_val = nullptr;
    switch (interpolation) {
    case air::Interpolation::center_perspective:
      interpolated_val = ctx.air.CreateInterpolateAtCenter(interpolant, true);
      break;
    case air::Interpolation::center_no_perspective:
      interpolated_val = ctx.air.CreateInterpolateAtCenter(interpolant, false);
      break;
    case air::Interpolation::centroid_perspective:
      interpolated_val = ctx.air.CreateInterpolateAtCentroid(interpolant, true);
      break;
    case air::Interpolation::centroid_no_perspective:
      interpolated_val = ctx.air.CreateInterpolateAtCentroid(interpolant, false);
      break;
    case air::Interpolation::sample_perspective:
      assert(~sampleidx_at);
      interpolated_val = ctx.air.CreateInterpolateAtSample(interpolant, ctx.function->getArg(sampleidx_at), true);
      break;
    case air::Interpolation::sample_no_perspective:
      assert(~sampleidx_at);
      interpolated_val = ctx.air.CreateInterpolateAtSample(interpolant, ctx.function->getArg(sampleidx_at), false);
      break;
    case air::Interpolation::flat:
      assert(0 && "unhandled interpolant mode");
      break;
    }
    store_at_vec4_array_masked(
        ctx, ctx.resource.input.type_float4, ctx.resource.input.ptr_float4, const_index, interpolated_val, mask
    );
  };
}

IRStep
pop_output_reg(uint32_t from_reg, uint32_t mask, uint32_t to_element, std::array<int, 4> channels) {
  return [=](context ctx, pvalue ret) {
    auto const_index = llvm::ConstantInt::get(ctx.llvm, llvm::APInt{32, from_reg, false});
    auto ivec4 = load_from_array_at(ctx, ctx.resource.output.type_int4, ctx.resource.output.ptr_int4, const_index);
    auto desired_type = ctx.function->getReturnType()->getStructElementType(to_element);
    uint32_t stored_mask = 0;
    for (unsigned c = 0; c < channels.size(); c++)
      stored_mask |= (mask >> channels[c] & 1) << c;
    auto stored = ctx.builder.CreateShuffleVector(ivec4, channels);
    auto value = to_desired_type_from_int_vec4(ctx, stored, desired_type, stored_mask);
    return ctx.builder.CreateInsertValue(ret, value, {to_element});
  };
}

// a render target array index or viewport index output, which a view instanced draw adds its location to
// (llvm::air::AIRBuilder::ViewLayer, ViewViewport)
IRStep
pop_output_view_index(uint32_t from_reg, uint32_t mask, uint32_t to_element, bool viewport) {
  return [=, pop = pop_output_reg(from_reg, mask, to_element)](context ctx, pvalue ret) {
    auto value = pop(ctx, ret);
    auto offset = viewport ? ctx.air.ViewViewport : ctx.air.ViewLayer;
    if (!offset)
      return value;
    auto index = ctx.builder.CreateExtractValue(value, {to_element});
    return ctx.builder.CreateInsertValue(value, ctx.builder.CreateAdd(index, offset), {to_element});
  };
}

IRStep
pop_output_reg_fix_unorm(uint32_t from_reg, uint32_t mask, uint32_t to_element) {
  return [=](context ctx, pvalue ret) {
    auto const_index = llvm::ConstantInt::get(ctx.llvm, llvm::APInt{32, from_reg, false});
    auto fvec4 = load_from_array_at(ctx, ctx.resource.output.type_float4, ctx.resource.output.ptr_float4, const_index);
    auto delta = llvm::ConstantFP::get(ctx.types._float4, 1.0f / 127500.0f); /* magic delta ?! */
    return ctx.builder.CreateInsertValue(ret, ctx.builder.CreateFSub(fvec4, delta), {to_element});
  };
}

IRStep
pop_output_reg_sanitize_pos(uint32_t from_reg, uint32_t mask, uint32_t to_element) {
  return [=](context ctx, pvalue ret) {
    auto const_index = llvm::ConstantInt::get(ctx.llvm, llvm::APInt{32, from_reg, false});
    auto fvec4 = load_from_array_at(ctx, ctx.resource.output.type_float4, ctx.resource.output.ptr_float4, const_index);
    return ctx.builder.CreateInsertValue(ret, ctx.air.SanitizePosition(fvec4), {to_element});
  };
}

// an output register's components as one int
static pvalue
output_int(context ctx, uint32_t from_reg, uint32_t mask) {
  auto ivec4 = load_from_array_at(
      ctx, ctx.resource.output.type_int4, ctx.resource.output.ptr_int4, ctx.builder.getInt32(from_reg)
  );
  return to_desired_type_from_int_vec4(ctx, ivec4, ctx.types._int, mask);
}

IREffect
pop_mesh_output_render_target_array_index(uint32_t from_reg, uint32_t mask, pvalue primitive_id) {
  return [=](context ctx) {
    ctx.air.CreateSetMeshRenderTargetArrayIndex(primitive_id, output_int(ctx, from_reg, mask));
  };
}

IREffect
pop_mesh_output_primitive_id(uint32_t from_reg, uint32_t mask, pvalue primitive_id) {
  return [=](context ctx) { ctx.air.CreateSetMeshPrimitiveID(primitive_id, output_int(ctx, from_reg, mask)); };
}

// layer 0 for a primitive of a shader that names none, in a view instanced draw (SM50ShaderInternal::mesh_handlers)
IREffect
pop_mesh_output_default_render_target_array_index(pvalue primitive_id) {
  return [=](context ctx) { ctx.air.CreateSetMeshRenderTargetArrayIndex(primitive_id, ctx.builder.getInt32(0)); };
}

// viewport 0 for a primitive of a shader that names none (SM50ShaderInternal::mesh_handlers)
IREffect
pop_mesh_output_default_viewport_array_index(pvalue primitive_id) {
  return [=](context ctx) { ctx.air.CreateSetMeshViewportArrayIndex(primitive_id, ctx.builder.getInt32(0)); };
}

IREffect
pop_mesh_output_viewport_array_index(uint32_t from_reg, uint32_t mask, pvalue primitive_id) {
  return [=](context ctx) { ctx.air.CreateSetMeshViewportArrayIndex(primitive_id, output_int(ctx, from_reg, mask)); };
}

IREffect
pop_mesh_output_position(uint32_t from_reg, uint32_t mask, pvalue vertex_id) {
  return [=](context ctx) {
    auto result = load_from_array_at(
        ctx, ctx.resource.output.type_float4, ctx.resource.output.ptr_float4, ctx.builder.getInt32(from_reg)
    );
    ctx.air.CreateSetMeshPosition(vertex_id, result);
  };
}

IREffect
pop_mesh_output_vertex_data(
    uint32_t from_reg, uint32_t mask, uint32_t idx, pvalue vertex_id, air::MSLScalerOrVectorType desired_type
) {
  return [=](context ctx) {
    auto ivec4 = load_from_vec4_array_masked(
        ctx, ctx.resource.output.type_int4, ctx.resource.output.ptr_int4, ctx.builder.getInt32(from_reg), mask
    );
    auto result = to_desired_type_from_int_vec4(ctx, ivec4, air::get_llvm_type(desired_type, ctx.llvm), mask);
    ctx.air.CreateSetMeshVertexData(vertex_id, idx, result);
  };
}

IREffect
pull_vertex_input(
  air::FunctionSignatureBuilder &func_signature, uint32_t to_reg, uint32_t mask,
  SM50_IA_INPUT_ELEMENT element_info, uint32_t slot_mask
) {
  auto vbuf_table = func_signature.DefineInput(air::ArgumentBindingBuffer{
    .buffer_size = {},
    .location_index = SM50_BINDING_INDEX_VERTEX_BUFFER,
    .array_size = 0,
    .memory_access = air::MemoryAccess::read,
    .address_space = air::AddressSpace::constant,
    .type = air::msl_uint,
    .arg_name = "vertex_buffers",
    .raster_order_group = {},
  });
  return [=](context ctx) {
    auto &types = ctx.types;
    auto &builder = ctx.builder;
    pvalue index;                   // uint
    if (element_info.step_function) // per_instance
    {
      if (element_info.step_rate) {
        index = builder.CreateAdd(
          ctx.resource.base_instance_id,
          builder.CreateUDiv(
            ctx.resource.instance_id,
            builder.getInt32(element_info.step_rate)
          )
        );
      } else {
        // 0 takes special meaning, that the instance data should never be
        // stepped at all
        index = ctx.resource.base_instance_id;
      }
    } else {
      index = ctx.resource.vertex_id_with_base;
    }
    if (!ctx.resource.vertex_buffer_table) {
      ctx.resource.vertex_buffer_table = ctx.builder.CreateBitCast(
        ctx.function->getArg(vbuf_table),
        ctx.types._mullion_vertex_buffer_entry->getPointerTo((uint32_t
        )air::AddressSpace::constant)
      );
    }
    unsigned int shift = 32u - element_info.slot;
    unsigned int vertex_buffer_entry_index =
      element_info.slot ? __builtin_popcount((slot_mask << shift) >> shift) : 0;
    auto vertex_buffer_table = ctx.resource.vertex_buffer_table;
    auto vertex_buffer_entry = builder.CreateLoad(
      types._mullion_vertex_buffer_entry,
      builder.CreateConstGEP1_32(
        types._mullion_vertex_buffer_entry, vertex_buffer_table,
        vertex_buffer_entry_index
      )
    );
    auto base_addr = builder.CreateExtractValue(vertex_buffer_entry, {0});
    auto stride = builder.CreateExtractValue(vertex_buffer_entry, {1});
    auto byte_offset = builder.CreateAdd(
      builder.CreateMul(stride, index),
      builder.getInt32(element_info.aligned_byte_offset)
    );
    auto vec4 = air::pull_vec4_from_addr(
      {ctx.llvm, ctx.module, ctx.builder, ctx.types, ctx.air}, (air::MTLAttributeFormat)element_info.format, base_addr, byte_offset,
      builder.CreateExtractValue(vertex_buffer_entry, {2})
    );
    if (vec4->getType() == types._float4) {
      store_at_vec4_array_masked(
        ctx, ctx.resource.input.type_float4, ctx.resource.input.ptr_float4, builder.getInt32(element_info.reg), vec4,
        mask
      );
    } else {
      assert(vec4->getType() == types._int4);
      store_at_vec4_array_masked(
        ctx, ctx.resource.input.type_int4, ctx.resource.input.ptr_int4, builder.getInt32(element_info.reg), vec4,
        mask
      );
    }
  };
}

llvm::Expected<llvm::BasicBlock *> convert_basicblocks(
  BasicBlock *entry, context &ctx, llvm::BasicBlock *return_bb
) {
  auto &context = ctx.llvm;
  auto &builder = ctx.builder;
  auto function = ctx.function;
  std::unordered_map<BasicBlock *, llvm::BasicBlock *> visited;
  std::vector<std::pair<BasicBlock *, llvm::BasicBlock *>> visit_order;

  std::stack<BasicBlock *> block_to_visit;
  block_to_visit.push(entry);

  dxbc::Converter dxbc(ctx.air, ctx, ctx.resource);

  while (!block_to_visit.empty()) {
    auto current = block_to_visit.top();
    block_to_visit.pop();
    if (visited.contains(current)) continue;
    auto inserted = visited.insert({current, llvm::BasicBlock::Create(context, current->debug_name, function)});
    visit_order.push_back(*inserted.first);
    std::visit(
      patterns{
        [](BasicBlockUndefined) {
          return;
        },
        [&](BasicBlockReturn ret) {
          return;
        },
        [&](BasicBlockUnconditionalBranch uncond) {
          block_to_visit.push(uncond.target);
        },
        [&](BasicBlockConditionalBranch cond) {
          block_to_visit.push(cond.true_branch);
          block_to_visit.push(cond.false_branch);
        },
        [&](const BasicBlockSwitch &swc) {
          block_to_visit.push(swc.case_default);
          for (auto &[val, case_bb] : swc.cases) {
            block_to_visit.push(case_bb);
          }
        },
        [&](BasicBlockInstanceBarrier instance)  {
          block_to_visit.push(instance.active);
          block_to_visit.push(instance.sync);
        },
        [&](BasicBlockHullShaderWriteOutput hull_end)  {
          block_to_visit.push(hull_end.epilogue);
        },
        [&](BasicBlockCall call) {
          block_to_visit.push(call.return_point);
        },
        [&](BasicBlockDXIL dxil) {
          block_to_visit.push(dxil.next);
        },
      },
      current->target
    );
  }

  auto load_condition = [&dxbc, &builder](SrcOperand src, bool non_zero_test) {
    auto element = dxbc.LoadOperand(src, kMaskComponentX);
    if (non_zero_test)
      return builder.CreateICmpNE(element, builder.getInt32(0));
    else
      return builder.CreateICmpEQ(element, builder.getInt32(0));
  };

  auto bb_pop = builder.GetInsertBlock();
  for (auto &[current, bb] : visit_order) {
    builder.SetInsertPoint(bb);

    current->instructions.for_each(dxbc);

    if (auto err = std::visit(
          patterns{
            [](BasicBlockUndefined) -> llvm::Error {
              return llvm::make_error<UnsupportedFeature>(
                "unexpected undefined basicblock"
              );
            },
            [&](BasicBlockUnconditionalBranch uncond) -> llvm::Error {
              auto target_bb = visited[uncond.target];
              builder.CreateBr(target_bb);
              return llvm::Error::success();
            },
            [&](BasicBlockConditionalBranch cond) -> llvm::Error {
              auto target_true_bb = visited[cond.true_branch];
              auto target_false_bb = visited[cond.false_branch];
              auto test = load_condition(cond.cond.operand, cond.cond.test_nonzero);
              builder.CreateCondBr(test, target_true_bb, target_false_bb);
              return llvm::Error::success();
            },
            [&](const BasicBlockSwitch &swc) -> llvm::Error {
              auto value = dxbc.LoadOperand(swc.value, kMaskComponentX);
              auto switch_inst = builder.CreateSwitch(
                value, visited[swc.case_default], swc.cases.size()
              );
              for (auto &[val, case_bb] : swc.cases) {
                switch_inst->addCase(
                  llvm::ConstantInt::get(context, llvm::APInt(32, val)),
                  visited[case_bb]
                );
              }
              return llvm::Error::success();
            },
            [&](BasicBlockReturn ret) -> llvm::Error {
              // we have done here!
              // unconditional jump to return bb
              builder.CreateBr(return_bb);
              return llvm::Error::success();
            },
            [&](BasicBlockInstanceBarrier instance) -> llvm::Error {
              auto target_true_bb = visited[instance.active];
              auto target_false_bb = visited[instance.sync];
              builder.CreateCondBr(
                ctx.builder.CreateICmp(
                  llvm::CmpInst::ICMP_ULT,
                  ctx.resource.thread_id_in_patch,
                  ctx.builder.getInt32(instance.instance_count)
                ),
                target_true_bb, target_false_bb
              );
              return llvm::Error::success();
            },
            [&](BasicBlockHullShaderWriteOutput hull_end) -> llvm::Error {
              auto active = llvm::BasicBlock::Create(
                context, "write_control_point", function
              );
              auto sync = llvm::BasicBlock::Create(
                context, "write_control_point_end", function
              );

              builder.CreateCondBr(
                ctx.builder.CreateICmp(
                  llvm::CmpInst::ICMP_ULT,
                  ctx.resource.thread_id_in_patch,
                  ctx.builder.getInt32(hull_end.instance_count)
                ),
                active, sync
              );
              builder.SetInsertPoint(active);

              auto src = builder.CreateBitCast(
                  ctx.resource.hull_cp_passthrough_src,
                  ctx.resource.hull_cp_passthrough_type->getPointerTo(
                      ctx.resource.hull_cp_passthrough_src->getType()->getPointerAddressSpace()
                  )
              );
              builder.CreateStore(
                  builder.CreateLoad(ctx.resource.hull_cp_passthrough_type, src), ctx.resource.hull_cp_passthrough_dst
              );

              builder.CreateBr(sync);
              builder.SetInsertPoint(sync);
              ctx.air.CreateBarrier(llvm::air::MemFlags::Threadgroup);

              auto target_bb = visited[hull_end.epilogue];
              builder.CreateBr(target_bb);
              return llvm::Error::success();
            },
            [](BasicBlockCall) -> llvm::Error {
              return llvm::make_error<UnsupportedFeature>(
                "call terminator must be lowered"
              );
            },
            [&](BasicBlockDXIL dxil) -> llvm::Error {
              auto from = builder.GetInsertBlock();
              auto body = convert_dxil(dxil.shader, ctx, dxil.function, visited[dxil.next]);
              if (!body)
                return body.takeError();
              builder.SetInsertPoint(from);
              builder.CreateBr(*body);
              return llvm::Error::success();
            },
          },
          current->target
        )) {
      return err;
    };
  };
  assert(visited.count(entry) == 1);
  builder.SetInsertPoint(bb_pop);
  return visited[entry];
}

} // namespace mullion::dxbc
