dxbc_parser_src = files([
  'DXBCUtils.cpp',
  'BlobContainer.cpp',
  'ShaderBinary.cpp',
])

dxbc_parser_args = [
  '-Wno-extern-c-compat',
  '-Wno-unknown-pragmas',
]

dxbc_parser_lib = static_library('DXBCParser', dxbc_parser_src,
  include_directories : [ mullion_include_path ],
  cpp_args            : [ dxbc_parser_args ],
)

dxbc_parser_dep = declare_dependency(
  link_with           : [ dxbc_parser_lib ],
  include_directories : [ mullion_include_path ],
)

if wow64
  subdir_done()
endif

dxbc_parser_native_lib = static_library('DXBCParserNative', dxbc_parser_src,
  include_directories : [ mullion_native_include_path ],
  cpp_args            : [ dxbc_parser_args ],
  native              : mullion_crossbuild,
)

dxbc_parser_native_dep = declare_dependency(
  link_with           : [ dxbc_parser_native_lib ],
  include_directories : [ mullion_native_include_path ],
)
