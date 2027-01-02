mullion_src = [
  '../dxgi/dxgi.cpp',
  '../dxgi/dxgi_adapter.cpp',
  '../dxgi/dxgi_factory.cpp',
  '../dxgi/dxgi_options.cpp',
  '../dxgi/dxgi_output.cpp',
  'mullion_format.cpp',
  'mullion_names.cpp',
  'mullion_command_queue.cpp',
  'mullion_command.cpp',
  'mullion_capture.cpp',
  'mullion_info.cpp',
  'mullion_router.cpp',
  'mullion_archive.cpp',
  'mullion_device.cpp',
  'mullion_compile.cpp',
  'mullion_buffer.cpp',
  'mullion_texture.cpp',
  'mullion_texture_info.cpp',
  'mullion_texture_pool.cpp',
  'mullion_context.cpp',
  'mullion_dynamic.cpp',
  'mullion_staging.cpp',
  'mullion_hud_state.cpp',
  'mullion_allocation.cpp',
  'mullion_presenter.cpp',
  'mullion_async_presenter.cpp',
  'mullion_sampler.cpp',
  'mullion_resource_initializer.cpp',
  'mullion_shader_cache.cpp',
  'mullion_scaler.cpp',
  'mullion_subresource.cpp',
  'mullion_deptrack.cpp',
  'mullion_counter.cpp',
  'mullion_memory.cpp',
  'mullion_heartbeat.cpp',
  'mullion_resident.cpp',
  'mullion_fence.cpp',
  'mullion_keyed_mutex.cpp',
  'mullion_shared_texture.cpp',
  'mullion_workarounds.cpp',
  'mullion_tessellation_templates.cpp',
]

mullion_shaders = []
foreach language, target : {'3.2': '--target=air64-apple-macos15.0', '4.0': '-mmacosx-version-min=26.0'}
  name = 'mullion_command_' + language.replace('.', '')
  compiler = [xcrun, '-sdk', 'macosx', 'metal', '-std=metal' + language, target]
  command_ir = custom_target(name,
    input: 'mullion_command.metal',
    depend_files: 'mullion_command_constants.hpp',
    output: name + '.air',
    command: compiler + ['-c', '@INPUT@', '-o', '@OUTPUT@'],
  )
  # empty bounds and watertight edge tests depend on infinities and precise arithmetic.
  ray_ir = custom_target(name + '_ray',
    input: 'mullion_ray.metal',
    depend_files: ['mullion_command_constants.hpp', 'mullion_bvh.h', '../airconv/airconv_ray_query.h',
                   '../airconv/airconv_bvh_read.h', '../airconv/airconv_bvh.h', '../airconv/airconv_ray.h'],
    output: name + '_ray.air',
    command: compiler + ['-fno-fast-math', '-c', '@INPUT@', '-o', '@OUTPUT@'],
  )
  mullion_shaders += [custom_target(name + '_library',
    input: [command_ir, ray_ir],
    output: name + '.metallib',
    command: [xcrun, '-sdk', 'macosx', 'metallib', '-o', '@OUTPUT@', '@INPUT@'],
  )]
endforeach

mullion_shaders_header = hexdump_generator.process(mullion_shaders)

immediate_src = [
  '../d3d11/d3d11_class_linkage.cpp',
  '../d3d11/d3d11_device.cpp',
  '../d3d11/d3d11_input_layout.cpp',
  '../d3d11/d3d11_inspection.cpp',
  '../d3d11/d3d11_query.cpp',
  '../d3d11/d3d11_shader.cpp',
  '../d3d11/d3d11_state_object.cpp',
  '../d3d11/d3d11_swapchain.cpp',
  '../d3d11/d3d11_buffer.cpp',
  'mullion_immediate.cpp',
  '../d3d11/d3d11_resource_helper.cpp',
  '../d3d11/d3d11_resource_view_helper.cpp',
  '../d3d11/d3d11_texture_device.cpp',
  '../d3d11/d3d11_texture_linear.cpp',
  '../d3d11/d3d11_texture_dynamic.cpp',
  '../d3d11/d3d11_resource_staging.cpp',
  '../d3d11/d3d11_pipeline.cpp',
  '../d3d11/d3d11_pipeline_cache.cpp',
  '../d3d11/d3d11_context_imm.cpp',
  '../d3d11/d3d11_context_def.cpp',
  '../d3d11/d3d11_multithread.cpp',
  '../d3d11/d3d11_fence.cpp',
  '../d3d11/d3d11_on12.cpp',

  '../d3d10/d3d10_buffer.cpp',
  '../d3d10/d3d10_device.cpp',
  '../d3d10/d3d10_state_object.cpp',
  '../d3d10/d3d10_texture.cpp',
  '../d3d10/d3d10_util.cpp',
  '../d3d10/d3d10_view.cpp',
]

mullion_lib = shared_library('mullion', mullion_src, immediate_src, mullion_shaders_header, mullion_version,
  name_prefix         : '',
  dependencies        : [ util_dep, airconv_forward_dep, winemetal_dep, dxbc_parser_dep ],
  cpp_args            : mullion_crossbuild ? ['-DMULLION_BUILD'] : [],
  include_directories : [ mullion_include_path, include_directories('../dxgi', '../../tests/host/metal', '../airconv/shaders') ],
  install             : true,
  install_dir         : windows_native_install_dir,
)

mullion_dep = declare_dependency(
  link_with           : [ mullion_lib ],
  compile_args        : mullion_crossbuild ? ['-DMULLION_IMPORT'] : [],
  include_directories : [ mullion_include_path, include_directories('.') ],
)

if wine_builtin_dll
mullion_builtin = custom_target('postprocess_libmullion',
  input : mullion_lib,
  output: 'mullion.dll.postproc',
  command : [ winebuild, '--builtin', '@INPUT@' ],
  depends : winemetal_builtin,
  build_by_default : true
)
endif
