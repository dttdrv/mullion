d3d12_src = [
  'd3d12.cpp',
  'd3d12_buffer.cpp',
  'd3d12_command_allocator.cpp',
  'd3d12_command_list.cpp',
  'd3d12_command_queue.cpp',
  'd3d12_command_signature.cpp',
  'd3d12_descriptor_heap.cpp',
  'd3d12_device.cpp',
  'd3d12_fence.cpp',
  'd3d12_heap.cpp',
  'd3d12_pipeline_compute.cpp',
  'd3d12_pipeline_graphics.cpp',
  'd3d12_pipeline_replay.cpp',
  'd3d12_query_heap.cpp',
  'd3d12_resource_helper.cpp',
  'd3d12_root_signature.cpp',
  'd3d12_sampler.cpp',
  'd3d12_state_object.cpp',
  'd3d12_swapchain.cpp',
  'd3d12_texture.cpp',
  '../d3d10/d3d10_blob.cpp',
]

d3d12_ld_args      = ['-L' + windows_native_install_dir] # a nice trick to force relink
d3d12_link_depends = []

d3d12core_dll = shared_library('d3d12core', d3d12_src,
  name_prefix         : '',
  dependencies        : [ dxgi_dep, mullion_dep, airconv_forward_dep, util_dep, winemetal_dep, dxbc_parser_dep ],
  include_directories : [ mullion_include_path ],
  install             : true,
  install_dir         : windows_native_install_dir,
  vs_module_defs      : 'd3d12core.def',
  link_args           : d3d12_ld_args,
  link_depends        : [ d3d12_link_depends ],
)

# the loader applications link to
d3d12_dll = shared_library('d3d12', 'd3d12_loader.cpp',
  name_prefix         : '',
  link_with           : [ d3d12core_dll ],
  install             : true,
  install_dir         : windows_native_install_dir,
  vs_module_defs      : 'd3d12.def',
)

d3d12_dep = declare_dependency(
  link_with           : [ d3d12_dll ],
  include_directories : [ mullion_include_path, include_directories('.') ],
)

if wine_builtin_dll
d3d12_builtin = dxgi_builtin
foreach dll : [ d3d12core_dll, d3d12_dll ]
d3d12_builtin = custom_target('postprocess_lib' + dll.name(),
  input : dll,
  output: dll.name() + '.dll.postproc',
  command : [ winebuild, '--builtin', '@INPUT@' ],
  depends : d3d12_builtin,
  build_by_default : true
)
endforeach
endif
