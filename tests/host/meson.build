# tests of source that also builds for the host, run without a GPU or Wine: the suite 'host', which CI runs whole
test('host_async_present_ring', executable('host_async_present_ring', 'async_present_ring.cpp',
                                          override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_colorspace', executable('host_colorspace', 'colorspace.cpp',
                                 override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a display mode's frames paced on the screen's refreshes (mullion_pacing.hpp)
test('host_pacing', executable('host_pacing', 'pacing.cpp', override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
test('host_window_placement', executable('host_window_placement', 'window_placement.cpp',
                                         include_directories : include_directories('../../src/winemetal'),
                                         override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_display_cache', executable('host_display_cache', 'display_cache.cpp',
                                      include_directories : include_directories('../../src/winemetal'),
                                      override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_window_occlusion', executable('host_window_occlusion', 'window_occlusion.cpp',
                                         include_directories : include_directories('../../src/winemetal'),
                                         override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_geometry_budget', executable('host_geometry_budget', 'geometry_budget.cpp',
                                      include_directories : mullion_native_include_path,
                                      override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_viewport_enlargement',
     executable('host_viewport_enlargement', 'viewport_enlargement.cpp',
                include_directories : [mullion_include_path, mullion_native_include_path,
                                       include_directories('../../src/winemetal', '../../src/util')],
                cpp_args : ['-Wno-missing-field-initializers'],
                override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_format', executable('host_format', ['format.cpp', '../../src/util/util_string.cpp'],
                             include_directories : mullion_native_include_path,
                             override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the memory budget never rises with macOS's memory pressure (mullion_budget.hpp)
test('host_budget', executable('host_budget', 'budget.cpp', override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
test('host_compute_groups', executable('host_compute_groups', 'compute_groups.cpp',
                                      override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_clear_regions', executable('host_clear_regions', 'clear_regions.cpp',
                                     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_heap_retry', executable('host_heap_retry', 'heap_retry.cpp',
                                  override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_recording_arena',
     executable('host_recording_arena', 'recording_arena.cpp',
                include_directories : [mullion_native_include_path, include_directories('../../src/util')],
                override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_rc_self_move', executable('host_rc_self_move', 'rc.cpp',
                                    override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_metal_reference', executable('host_metal_reference', 'metal_reference.cpp',
                                       override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_packed_variant_list', executable('host_packed_variant_list', 'packed_variant_list.cpp',
                                           override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_command_list', executable('host_command_list', 'command_list.cpp',
                                     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_private_data', executable('host_private_data', ['private_data.cpp', '../../src/util/com/com_private_data.cpp'],
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_denorm', executable('host_denorm', 'denorm.cpp', include_directories : include_directories('metal'),
                             override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_tessellator',
     executable('host_tessellator', ['tessellator.cpp', '../reference/reference.cpp'],
                include_directories : include_directories('metal', '../../src/airconv', '../../src/airconv/shaders', '../../libs'),
                # the reference's and the Metal source's, neither written for this compiler's warnings
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     # every factor and partitioning on one core: about 270 s on CI's runner, past 300 s when the runner is loaded
     suite : 'host', timeout : 900)
# the device's tessellation templates, made as the device makes them
test('host_tessellation_templates',
     executable('host_tessellation_templates',
                ['tessellation_templates.cpp', '../reference/reference.cpp',
                 '../../src/mullion/mullion_tessellation_templates.cpp'],
                include_directories : include_directories('metal', '../../src/airconv', '../../src/airconv/shaders',
                                                          '../../libs', '../../src/mullion'),
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 600)
# the converter's own functions, built for the host as the bridge links them, in one library the tests share: macOS
# scans a new executable for malware at its first launch, about 15 s for each that carried its own copy of LLVM
airconv_host_lib = shared_library('airconv_host', link_whole : [airconv_lib_darwin, dxbc_parser_native_lib],
                                  link_args : [llvm_ld_flags_darwin, llvm_deps_darwin], native : true)
airconv_host_dep = declare_dependency(link_with : airconv_host_lib,
                                      include_directories : [mullion_include_path, mullion_native_include_path,
                                                             include_directories('../../src/airconv')])
test('host_ray_dispatchers',
     executable('host_ray_dispatchers', 'ray_dispatchers.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_parse_shared',
     executable('host_parse_shared', 'parse_shared.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_parse_cache',
     executable('host_parse_cache', ['parse_cache.cpp', '../../src/util/sha1/sha1_util.cpp', '../../src/util/sha1/sha1.c'],
                include_directories : [include_directories('../../src/d3d12'), include_directories('../../src/util')],
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_coherent_version',
     executable('host_coherent_version', 'coherent_version.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_pixel_input_declarations',
     executable('host_pixel_input_declarations', 'pixel_input_declarations.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_geometry_payload',
     executable('host_geometry_payload', 'geometry_payload.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_geometry_packing',
     executable('host_geometry_packing', 'geometry_packing.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_switch_meld',
     executable('host_switch_meld', 'switch_meld.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_dxil_header',
     executable('host_dxil_header', 'dxil_header.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_position_invariance',
     executable('host_position_invariance', 'position_invariance.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_metallib_header',
     executable('host_metallib_header', 'metallib_header.cpp', include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
# which DXIL operations shaders use, for tests/coverage.py; it reads DXIL with the LLVM the converter is built with
executable('dxilops', ['dxilops.cpp'], include_directories : llvm_include_path_darwin,
           link_args : [ llvm_ld_flags_darwin, llvm_deps_darwin ], cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true)
# the pixel shaders need the other block ending from raster_vs.dxbc50. MULLION_HASHED adds more directories
# reproduce with tests/compare/compare.exe --compile DIR (compare.cpp raster_vs, main, vs_5_0, SDK 10.0.28000.2705)
test('host_dxbc_hash', executable('host_dxbc_hash', ['dxbchash.cpp'], override_options : ['cpp_std=c++20'], native : true),
     args : [meson.project_source_root() / 'tests/corpus'], suite : 'host')
# the bridge's shader store, which is Objective-C built as the bridge builds it
shader_store = executable('host_shader_store', ['shader_store.c', '../../src/winemetal/unix/cache.c'],
           include_directories : [mullion_include_path, include_directories('../../src/winemetal', '../../src/airconv')],
           c_args : ['-ObjC', '-w'],
           # the native architecture reaches only C++ links (the project's link arguments)
           link_args : ['-arch', native_compiler_arch, '-framework', 'Foundation', '-framework', 'Metal',
                        '-lsqlite3'],
           native : true)
test('host_shader_store', shader_store, suite : 'host', timeout : 120)
benchmark('host_shader_store', shader_store, args : ['bench'], suite : 'host', timeout : 120)
benchmark('host_shader_store_held', shader_store, args : ['bench-held'], suite : 'host', timeout : 120)
# converted texture reads and atomics through Apple's verifier, which xcrun finds beside Metal's compiler
test('host_texel_forms',
     executable('host_texel_forms', 'texel_forms.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 300)
test('host_simdgroup_barrier',
     executable('host_simdgroup_barrier', 'simdgroup_barrier.cpp',
                include_directories : llvm_include_path_darwin, dependencies : airconv_dep_darwin,
                cpp_args : ['-w', '-fno-rtti'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_air_opt',
     executable('host_air_opt', 'air_opt.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 300)
# through Apple's verifier like host_texel_forms, whose time a busy runner stretches as much (15 s to 117 s under the
# sanitizers on CI)
test('host_programmable_offsets',
     executable('host_programmable_offsets', 'programmable_offsets.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     args : files('../corpus/ps.1156335f9c0abca6.dxbc', '../corpus/ps.4cfe475e8f592b70.dxbc',
                  '../corpus/ps.5c2170707ec98f34.dxbc', '../corpus/ps.fd9f41d20fd99d26.dxbc'),
     suite : 'host', timeout : 300)
# SHA-1's digests; where the native compiler targets Arm, its blocks go through the ARMv8 SHA-1 instructions as an Arm build's do
test('host_sha1', executable('host_sha1', 'sha1.cpp', '../../src/util/sha1/sha1.c',
                           include_directories : include_directories('../../src/util'), override_options : ['cpp_std=c++20'],
                           native : true), suite : 'host')
test('host_diag_profile', find_program('python3', native : true), args : files('diag.py'), suite : 'host')
test('host_stages', find_program('python3', native : true), args : files('stages.py'), suite : 'host')
test('host_mutate', find_program('python3', native : true), args : files('mutate.py'), suite : 'host')
test('host_install', find_program('python3', native : true),
     args : files('install.py') + [meson.project_source_root() / 'install.sh'], suite : 'host')
test('host_compiler_install', find_program('python3', native : true),
     args : files('compiler_install.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_lock', find_program('python3', native : true),
     args : files('lock.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_kept', find_program('python3', native : true),
     args : files('kept.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_admission', find_program('python3', native : true),
     args : files('admission.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_frames', find_program('python3', native : true),
     args : files('frames.py') + [meson.project_source_root() / 'tools/frames.py'], suite : 'host')
test('host_perf_results', find_program('python3', native : true), args : files('perf_results.py'), suite : 'host')
test('host_metal_target', find_program('python3', native : true), args : [files('metal_target.py'), d3d11_dll, macos_min],
     suite : 'host')
# the option names in src/ and in mullion.conf held against each other in both directions, over this tree and over
# fixtures that must fail -- a guard nobody showed failing is a guard nobody can trust
test('host_config_keys', find_program('python3', native : true),
     args : files('config_keys.py') + [meson.project_source_root()], suite : 'host')
# every field of the shader compilation arguments a 32-bit program's are rebuilt into, assigned from them
test('host_thunk32_args', find_program('python3', native : true),
     args : files('thunk32_args.py') + [meson.project_source_root()], suite : 'host')
# the router's rules, every one of them, without a GPU or a Windows: the policy takes its input as an argument, so
# precedence, the environment and the 32-bit rule are all reachable here
test('host_router', executable('host_router', 'router.cpp', override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_render_pass_descriptor',
     executable('host_render_pass_descriptor', 'render_pass_descriptor.cpp',
                include_directories : include_directories('../../src/winemetal'),
                cpp_args : ['-x', 'objective-c++'],
                link_args : ['-framework', 'Foundation', '-framework', 'Metal'],
                override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
