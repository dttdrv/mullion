native_llvm_path = get_option('native_llvm_path')

if not native_llvm_path.startswith('/')
  # Meson only allows relative include paths in case the toolchains are located inside
  # of the project source root, so handle that here.
  llvm_include_path_darwin = include_directories(join_paths('../../..', native_llvm_path, 'include'))
  native_llvm_path = join_paths(meson.project_source_root(), native_llvm_path)
else
  llvm_include_path_darwin = include_directories(join_paths(native_llvm_path, 'include'))
endif

# the LLVM libraries the converter links: an LLVM with llvm-config names them (and its system libraries); the
# minimal static build without one links the list in ../meson.build
llvm_config_darwin = join_paths(native_llvm_path, 'bin/llvm-config')
if import('fs').is_file(llvm_config_darwin)
  llvm_components_darwin = ['bitwriter', 'passes', 'irreader', 'bitreader']
  llvm_deps_darwin = run_command(llvm_config_darwin, '--link-static', '--libs', llvm_components_darwin,
                                 check : true).stdout().strip().split()
  # zstd is linked statically below; a dylib (Homebrew's z3) is what the converter does not use
  foreach lib : run_command(llvm_config_darwin, '--link-static', '--system-libs', llvm_components_darwin,
                            check : true).stdout().strip().split()
    if lib != '-lzstd' and not lib.endswith('.dylib')
      llvm_deps_darwin += lib
    endif
  endforeach
else
  llvm_deps_darwin = llvm_deps
endif

llvm_ld_flags_darwin = [
  '-L'+join_paths(native_llvm_path, 'lib'),
  '-lm', '-lz', '-lcurses', '-lxml2'
]

if native_llvm_path.startswith('/usr/local/opt') or native_llvm_path.startswith('/opt/homebrew/opt')
  homebrew_prefix = native_llvm_path.startswith('/opt/homebrew/opt') ? '/opt/homebrew' : '/usr/local'
  llvm_ld_flags_darwin = [
    llvm_ld_flags_darwin,
    join_paths(homebrew_prefix, 'opt/zstd/lib/libzstd.a')
  ]
  # newer LLVM formulae keep libunwind in lib/unwind
  unwind_dir = run_command('test', '-f', join_paths(native_llvm_path, 'lib/libunwind.a'), check : false).returncode() == 0 ? 'lib' : 'lib/unwind'
  llvm_ld_flags_darwin += join_paths(native_llvm_path, unwind_dir, 'libunwind.a')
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
  link_args           : [ llvm_ld_flags_darwin, llvm_deps_darwin ] # meh
)

executable('airconv', airconv_src + airconv_cli_src,
  include_directories : [ mullion_include_path, llvm_include_path_darwin ],
  cpp_args            : [ airconv_args ],
  dependencies        : [ dxbc_parser_native_dep ],
  link_args           : [ llvm_ld_flags_darwin, llvm_deps_darwin ],
  native              : mullion_crossbuild
)