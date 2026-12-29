winemetal_src = [
  '../winemetal/winemetal_thunks.c',
  '../winemetal/unix/dispatch.c',
  '../winemetal/unix/metal_device.c',
  '../winemetal/unix/metal_encoders.c',
  '../winemetal/unix/metalfx.c',
  '../winemetal/unix/window_display.c',
  '../winemetal/unix/ipc_sync.c',
  '../winemetal/unix/diagnostics.c',
  '../winemetal/unix/airconv_bridge.c',
  '../winemetal/unix/cache.c',
]
winemetal_link_depends = []

winemetal_ld_args = [
  '-weak_framework', 'CoreFoundation', '-weak_framework', 'Metal',
  '-framework', 'MetalFX', '-weak_framework', 'Foundation',
  '-weak_framework', 'CoreGraphics', '-weak_framework', 'QuartzCore',
  '-weak_framework', 'ColorSync',   '-weak_framework', 'Cocoa', '-weak_framework', 'IOKit',
  '-lsqlite3',
]

winemetal_dll = shared_library('winemetal', winemetal_src,
  name_prefix         : '',
  dependencies        : [ airconv_dep_darwin ],
  include_directories : [ mullion_include_path, include_directories('.') ],
  c_args              : ['-ObjC', '-DMULLION_NATIVE=1'],
  link_args           : winemetal_ld_args,
  build_rpath         : '@loader_path/:@loader_path/../../',
)

winemetal_dep = declare_dependency(
  link_with           : [ winemetal_dll ],
  include_directories : [ include_directories('../winemetal') ],
)
