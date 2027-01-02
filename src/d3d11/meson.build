d3d11_res = wrc_generator.process('version.rc')

d3d11_ld_args      = ['-L' + windows_native_install_dir] # a nice trick to force relink
d3d11_link_depends = []

d3d11_dll = shared_library('d3d11', 'd3d11.cpp', d3d11_res,
  name_prefix         : '',
  dependencies        : [ dxgi_dep, mullion_dep ],
  include_directories : [ mullion_include_path ],
  install             : true,
  install_dir         : windows_native_install_dir,
  vs_module_defs      : 'd3d11.def',
  link_args           : d3d11_ld_args,
  link_depends        : [ d3d11_link_depends ],
)

d3d11_dep = declare_dependency(
  link_with           : [ d3d11_dll ],
  include_directories : [ mullion_include_path ],
)

if wine_builtin_dll
d3d11_builtin = custom_target('postprocess_libd3d11',
  input : d3d11_dll,
  output: 'd3d11.dll.postproc',
  command : [ winebuild, '--builtin', '@INPUT@' ],
  depends : dxgi_builtin,
  build_by_default : true
)
endif
