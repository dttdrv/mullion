nvngx_src = [
  'nvngx.cpp',
  'nvngx_d3d12.cpp',
]

nvngx_ld_args      = []
nvngx_link_depends = []

nvngx_dll = shared_library('nvngx', nvngx_src,
  name_prefix         : '',
  dependencies        : [ dxgi_dep, util_dep, winemetal_dep ],
  include_directories : [ mullion_include_path ],
  install             : true,
  install_dir         : windows_builtin_install_dir,
  link_args           : nvngx_ld_args,
  link_depends        : [ nvngx_link_depends ],
  install_tag         : 'nvext',
)

# always build as a wine-builtin dll
custom_target('postprocess_libnvngx',
  input : nvngx_dll,
  output: 'nvngx.dll.postproc',
  command : [ winebuild, '--builtin', '@INPUT@' ],
  depends : wine_builtin_dll ? dxgi_builtin : winemetal_builtin,
  build_by_default : true
)
