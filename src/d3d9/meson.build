d3d9_res = wrc_generator.process('version.rc')

d3d9_src = [
  'd3d9.cpp',
  'd3d9_buffer.cpp',
  'd3d9_direct3d.cpp',
  'd3d9_constants.cpp',
  'd3d9_device.cpp',
  'd3d9_device_draw.cpp',
  'd3d9_device_shader.cpp',
  'd3d9_device_state.cpp',
  'd3d9_device_targets.cpp',
  'd3d9_device_texture.cpp',
  'd3d9_device_transfer.cpp',
  'd3d9_ff_program.cpp',
  'd3d9_lights.cpp',
  'd3d9_on12.cpp',
  'd3d9_query.cpp',
  'd3d9_shader.cpp',
  'd3d9_shader_translator.cpp',
  'd3d9_state.cpp',
  'd3d9_state_block.cpp',
  'd3d9_vertex_declaration.cpp',
  'd3d9_swapchain.cpp',
  'd3d9_surface.cpp',
  'd3d9_texture.cpp',
]

d3d9_ld_args      = ['-L' + windows_native_install_dir] # a nice trick to force relink

d3d9_dll = shared_library('d3d9', d3d9_src, d3d9_res,
  name_prefix         : '',
  dependencies        : [
    dxgi_dep,
    mullion_dep,
    winemetal_dep,
    util_dep ],
  include_directories : [ mullion_include_path ],
  install             : true,
  install_dir         : windows_native_install_dir,
  vs_module_defs      : 'd3d9.def',
  link_args           : d3d9_ld_args,
)

d3d9_dep = declare_dependency(
  link_with           : [ d3d9_dll ],
  include_directories : [ mullion_include_path ],
)

if wine_builtin_dll
custom_target('postprocess_libd3d9',
  input : d3d9_dll,
  output: 'd3d9.dll.postproc',
  command : [ winebuild, '--builtin', '@INPUT@' ],
  depends : dxgi_builtin,
  build_by_default : true
)
endif
