airconv_src = files([
 'airconv_context.cpp',
 'air_type.cpp',
 'air_typed.cpp',
 'air_bitcode/AIRLegalize.cpp',
 'air_bitcode/AIRTyping.cpp',
 'air_bitcode/AIRValueEnumerator.cpp',
 'air_bitcode/AIRBitcodeWriter.cpp',
 'air_signature.cpp',
 'vertex_fetch.cpp',
 'dxbc_binding_sm50.cpp',
 'dxbc_binding_rootsig.cpp',
 'dxbc_converter.cpp',
 'dxbc_converter_gs.cpp',
 'dxbc_converter_ts.cpp',
 'dxbc_converter_vrs.cpp',
 'dxbc_converter_basicblock.cpp',
 'dxbc_converter_cfg.cpp',
 'dxbc_instructions.cpp',
 'dxbc_signature.cpp',
 'dxil_converter.cpp',
 'metallib_writer.cpp',
 'nt/air_builder.cpp',
 'nt/dxbc_converter_base.cpp',
 'transforms/count_exchanges.cpp',
 'transforms/guard_out_of_bounds.cpp',
 'transforms/drop_texture_fences.cpp',
 'transforms/hoist_derivatives.cpp',
 'transforms/hoist_loads.cpp',
 'transforms/sample_broken_quads.cpp',
 'transforms/lower_16bit_texread.cpp',
 'transforms/merge_sample_branches.cpp',
 'transforms/merge_minmax_branches.cpp',
 'transforms/simdgroup_implicit_membarrier.cpp',
 'transforms/waiting_loops.cpp',
])

airconv_cli_src = files(['airconv_cli.cpp'])

airconv_args = [
  '-Wno-extern-c-compat',
  # LLVM
  '-fno-exceptions',
  '-funwind-tables',
  '-fno-rtti',
  '-D_FILE_OFFSET_BITS=64',
  '-D__STDC_CONSTANT_MACROS',
  '-D__STDC_FORMAT_MACROS',
  '-D__STDC_LIMIT_MACROS',
]

if clangpp.has_argument('-Wno-unnecessary-virtual-specifier')
  # LLVM
  airconv_args += ['-Wno-unnecessary-virtual-specifier']
endif

airconv_forward_dep = declare_dependency(
  include_directories : [ mullion_include_path, include_directories('.') ],
)

if wow64
  subdir_done()
endif

airconv_shaders = [
  'shaders/air_denorm.metal',
  'shaders/air_msad.metal',
  'shaders/air_samplepos.metal',
  'shaders/air_tessellation.metal',
]

airconv_shaders_ir = metalir_generator.process(
  airconv_shaders,
  extra_args: ['-std=metal3.1', '--target=air64-apple-macos14.0'],
)
airconv_shaders_header = hexdump_generator.process(airconv_shaders_ir)

airconv_src += airconv_shaders_header

ray_query_ir = custom_target('air_ray_query',
  input: 'shaders/air_ray_query.metal',
  depend_files: ['airconv_ray_query.h', 'airconv_bvh_read.h', 'airconv_bvh.h', 'airconv_ray.h'],
  output: 'air_ray_query.air',
  command: [xcrun, '-sdk', 'macosx', 'metal', '-std=metal3.1', '--target=air64-apple-macos14.0',
            '-fno-fast-math', '-c', '@INPUT@', '-o', '@OUTPUT@'],
)
airconv_src += hexdump_generator.process(ray_query_ir)

subdir('darwin')
