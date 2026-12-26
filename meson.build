project('mullion', ['c', 'cpp'], version : 'v0.1', meson_version: '>=1.3.0', default_options : [ 
  'cpp_std=c++20', 
  'warning_level=2', 
  'build.cpp_std=c++20',
  'b_ndebug=if-release',
])

fs = import('fs')

mullion_crossbuild = meson.is_cross_build()

cpp = meson.get_compiler('cpp')
cc = meson.get_compiler('c')
clang = meson.get_compiler('c', native: true)
clangpp = meson.get_compiler('cpp', native: true)

cpu_family = host_machine.cpu_family()
wow64 = mullion_crossbuild and cpu_family == 'x86'

if build_machine.system() != 'darwin' or build_machine.cpu_family() != 'aarch64'
  error('Mullion requires an Apple silicon Mac')
endif
compilers = [clang, clangpp]
if mullion_crossbuild
  if host_machine.system() != 'windows' or cpu_family not in ['aarch64', 'x86']
    error('Use build-arm64ec.txt for ARM64X or build-win32.txt for WoW64')
  endif
  compilers += [cc, cpp]
  if not wow64
    foreach option : ['c_args', 'cpp_args', 'c_link_args', 'cpp_link_args']
      if not get_option(option).contains('-marm64x')
        error('Use build-arm64ec.txt with -marm64x for compilation and linking')
      endif
    endforeach
  endif
endif

foreach compiler : compilers
  if compiler.get_id() != 'clang' or not compiler.version().version_compare('>=23') or compiler.version().version_compare('>=24')
    error('Use Clang 23 for macOS and LLVM-MinGW with Clang 23 for Windows')
  endif
endforeach

mullion_include_dirs = [
  './include',
  './libs'
]

mullion_native_include_dirs = [
  './include/native/windows',
  './include/native/directx',
]

if not mullion_crossbuild
  mullion_include_dirs += mullion_native_include_dirs
endif

source_prefix_path = fs.relative_to(
    meson.project_source_root(),
    meson.project_build_root()
)

compiler_args = [
  '-Wimplicit-fallthrough',
  # gcc
  '-Wno-missing-field-initializers',
  '-Wno-unused-parameter',
  '-Wno-cast-function-type', # Needed for GetProcAddress.
  # clang
  '-Wno-unused-private-field',
  '-Wno-microsoft-exception-spec',
  '-Wno-extern-c-compat',
  '-Wno-unused-const-variable',
  '-Wno-missing-braces',
  '-fblocks',
  '-fmacro-prefix-map=' + source_prefix_path + '/=',
]

native_compiler_args = [
  '-Wimplicit-fallthrough',
  '-Wno-unused-parameter',
  '-Wno-unused-private-field',
  '-Wno-unused-const-variable',
  '-Wno-missing-braces',
  '-fblocks',
]

# undefined behaviour the compiler can see, or a call into an API the oldest supported macOS lacks: errors, so that
# no build carries one
hazard_args = [
  '-Werror=return-type',
  '-Werror=unsequenced',
  '-Werror=format-security',
  '-Werror=unguarded-availability-new',
]
compiler_args += hazard_args
native_compiler_args += hazard_args

link_args = []

compiler_args += [
  '-DNOMINMAX',
  '-D_WIN32_WINNT=0xa00',
]

link_args += [
  '-static',
  # -static is sufficient for clang, while c runtime will be linked to api-ms-win-crt-* (ucrt)
  # '-static-libgcc',
  # '-static-libstdc++',
  # We need to set the section alignment for debug symbols to
  # work properly as well as avoiding a memcpy from the Wine loader.
  '-Wl,--file-alignment=4096',
]

# Wine's built-in back traces only work with dwarf4 symbols
if get_option('debug')
  compiler_args += [
    '-gdwarf-4',
  ]
endif

mullion_include_path = include_directories(mullion_include_dirs)
mullion_native_include_path = include_directories(mullion_native_include_dirs)

if not fs.is_file('include/native/directx/d3d11.h')
  error('Don\'t forget to clone submodules. `git submodule update --init --recursive`')
endif

if mullion_crossbuild
  res_ext = '.o'
  wrc = find_program('windres')
  wrc_generator = generator(wrc,
    output    : [ '@BASENAME@' + res_ext ],
    arguments : [ '-i', '@INPUT@', '-o', '@OUTPUT@' ],
  )
else
  wrc           = find_program('touch')
  wrc_generator = generator(wrc, output : [ '@BASENAME@_ignored.h' ], arguments : [ '@OUTPUT@' ] )
endif

xcrun = find_program('xcrun')

metalir_generator = generator(xcrun,
  output    : [ '@BASENAME@.air'],
  arguments : [ '-sdk', 'macosx', 'metal', '-o', '@OUTPUT@', '-c', '@INPUT@', '@EXTRA_ARGS@'],
)

metallib_generator = generator(xcrun,
  output    : [ '@BASENAME@.metallib'],
  arguments : [ '-sdk', 'macosx', 'metallib', '-o', '@OUTPUT@', '@INPUT@'],
)

xxd = find_program('xxd')

hexdump_generator = generator(xxd,
  output    : [ '@BASENAME@.h'],
  arguments : [ '-n', '@BASENAME@', '-i', '@INPUT@', '@OUTPUT@'],
)

mullion_debug = get_option('mullion_debug')

if mullion_debug
add_project_arguments('-DMULLION_DEBUG=1', language: 'cpp')
endif

add_project_arguments('-DMULLION_PAGE_SIZE=4096', language: 'cpp')
# a no-copy buffer spans whole host VM pages independently of the guest's suballocation size.
host_page = run_command('getconf', 'PAGESIZE', check: true).stdout().strip()
add_project_arguments('-DMULLION_HOST_PAGE_SIZE=' + host_page, language: 'cpp')

# a build of a changed tree is numbered by the line of build_log that holds its commit and the hash of its diff (a new
# file counts once meson.build or another tracked file names it); a clean tree's build is its commit
mullion_version = vcs_tag(
  command: ['sh', '-c', '''v=$(git -C "$1" describe --always --dirty)
case $v in *-dirty) [ -n "$2" ] || { echo "$v"; exit; }
  k="$v $(git -C "$1" diff HEAD | git hash-object --stdin)"
  grep -qxF "$k" "$2" 2>/dev/null || echo "$k" >> "$2"
  echo "${v%-dirty} dev $(grep -nxF "$k" "$2" | cut -d: -f1)";;
*) echo "$v";; esac''', 'version', meson.project_source_root(), get_option('build_log')],
  input:  'version.h.in',
  output: 'version.h',
)

if mullion_crossbuild
  wine_builtin_dll = get_option('wine_builtin_dll')

  if wow64
    link_args += ['-Wl,--enable-stdcall-fixup', '-Wl,--kill-at']
  endif
  windows_builtin_install_dir = (wow64 ? 'i386' : cpu_family) + '-windows'
  windows_system_dir = wow64 ? 'syswow64' : 'system32'
  windows_native_install_dir = wine_builtin_dll ? windows_builtin_install_dir : windows_system_dir
  unix_install_dir = cpu_family + '-unix'
else
  wine_builtin_dll = false
  windows_native_install_dir = ''
endif

native_compiler_arch = 'arm64'

# clang 23 accepts these flags together. if a toolchain rejects the group, keep every flag it supports.
foreach lang : ['cpp', 'c']
  foreach for_build : [false, true]
    probe = meson.get_compiler(lang, native: for_build)
    flags = for_build ? native_compiler_args : compiler_args
    if not probe.has_multi_arguments(flags)
      flags = probe.get_supported_arguments(flags)
    endif
    add_project_arguments(flags, language: lang, native: for_build)
  endforeach

  probe = meson.get_compiler(lang)
  flags = link_args
  if not probe.has_multi_link_arguments(flags)
    flags = probe.get_supported_link_arguments(flags)
  endif
  add_project_link_arguments(flags, language: lang)
endforeach

# the oldest macOS Mullion runs on: the Metal bridge uses its APIs without asking whether they are there (residency
# sets, row-major matrices in acceleration structures) and asks for what is newer. a Metal library made for a newer
# macOS does not load on it, and the SDK's own version is the metal compiler's default
macos_min = '-mmacosx-version-min=15.0'
if mullion_crossbuild
  add_project_arguments(['-arch', native_compiler_arch], language: 'c',  native: true)
  add_project_arguments(['-arch', native_compiler_arch], language: 'cpp',  native: true)
  add_project_link_arguments(['-arch', native_compiler_arch], language: 'cpp',  native: true)
  add_project_arguments(macos_min, language: ['c', 'cpp'], native: true)
  add_project_link_arguments(macos_min, language: ['c', 'cpp'], native: true)
endif

subdir('libs')
subdir('src')

if get_option('enable_tests')
subdir('tests')
endif
