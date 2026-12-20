native_llvm_path = get_option('native_llvm_path')
if native_llvm_path == ''
  config = find_program('llvm-config', native : true, version : ['>=23', '<24'])
  native_llvm_path = run_command(config, '--prefix', check : true).stdout().strip()
endif

if not native_llvm_path.startswith('/')
  # Meson only allows relative include paths in case the toolchains are located inside
  # of the project source root, so handle that here.
  llvm_include_path_darwin = include_directories(join_paths('../../..', native_llvm_path, 'include'))
  native_llvm_path = join_paths(meson.project_source_root(), native_llvm_path)
else
  llvm_include_path_darwin = include_directories(join_paths(native_llvm_path, 'include'))
endif

# llvm-config reports the components this installation uses. CI also builds a prefix without tools.
llvm_config_darwin = native_llvm_path / 'bin/llvm-config'
llvm_ld_flags_darwin = ['-L' + (native_llvm_path / 'lib')]
if fs.is_file(llvm_config_darwin)
  components = ['bitwriter', 'passes', 'irreader', 'bitreader']
  llvm_deps_darwin = run_command(llvm_config_darwin, '--link-static', '--libs', components,
                                 check : true).stdout().strip().split()
  system_libs = run_command(llvm_config_darwin, '--link-static', '--system-libs', components,
                            check : true).stdout().strip().split()
  # a relocated LLVM can name a system library by path and another in the same directory by -l
  system_dirs = []
  foreach lib : system_libs
    if fs.is_absolute(lib)
      system_dirs += fs.parent(lib)
    endif
  endforeach
  foreach lib : system_libs
    if lib == '-lzstd'
      foreach dir : system_dirs
        if fs.is_file(dir / 'libzstd.a')
          lib = dir / 'libzstd.a'
          break
        endif
      endforeach
      llvm_deps_darwin += lib
    elif fs.name(lib) != 'libz3.dylib'
      # the converter never links LLVM's solver
      llvm_deps_darwin += lib
    endif
  endforeach
else
  llvm_deps_darwin = llvm_deps
  llvm_ld_flags_darwin += ['-lm', '-lz', '-lcurses', '-lxml2']
endif

airconv_lib_darwin = static_library('airconv', airconv_src,
  include_directories : [ mullion_include_path, llvm_include_path_darwin ],
  cpp_args            : [ airconv_args ],
  dependencies        : [ dxbc_parser_native_dep ],
  link_args           : llvm_ld_flags_darwin,
  native              : mullion_crossbuild
)

airconv_dep_darwin = declare_dependency(
  link_with           : [ airconv_lib_darwin ],
  include_directories : [ mullion_include_path, include_directories('..') ],
  link_args           : [ llvm_ld_flags_darwin, llvm_deps_darwin ]
)

executable('airconv', airconv_src + airconv_cli_src,
  include_directories : [ mullion_include_path, llvm_include_path_darwin ],
  cpp_args            : [ airconv_args ],
  dependencies        : [ dxbc_parser_native_dep ],
  link_args           : [ llvm_ld_flags_darwin, llvm_deps_darwin ],
  native              : mullion_crossbuild
)