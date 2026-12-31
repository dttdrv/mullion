# each test checks one contract of the D3D11 API; see the comment at the top of each file
d3d11_test_deps = [cpp.find_library('d3d11'), cpp.find_library('dxgi'), cpp.find_library('d3dcompiler_47')]

# the sources a test has beside its own
d3d11_test_sources = { 'tessellator': files('../reference/reference.cpp'),
                       'tessellation_streamout': files('../reference/reference.cpp') }
d3d11_test_links = { 'bridge_errors': [winemetal_dep], 'shared_resource': [winemetal_dep],
                     'ia_limits': [cpp.find_library('d3d10')] }
# the arguments a test compiles with
d3d11_test_args = { 'fullscreen': test_d3d12 ? ['-DTEST_D3D12'] : [] }
foreach name : ['blending', 'block_values', 'clear_values', 'clear_coalesce', 'constant_updates', 'depth_stencil', 'depth_values', 'discard', 'dxbc_arithmetic', 'dxbc_calls', 'dynamic_initial', 'format_blend', 'format_logic', 'format_msaa', 'format_values', 'generate_mips', 'ia_draws', 'ia_formats', 'ia_limits', 'ia_patches', 'logic', 'om_order', 'fragment_vertex_order', 'om_uav', 'raster', 'raster_bias', 'raster_samples', 'raster_state', 'resinfo', 'resolve', 'resolve_encoding', 'resource_dimensions', 'resource_usage', 'sample_mask', 'msaa8', 'coverage_blend', 'sample_positions', 'shader_groups', 'structured_copies', 'texture_updates', 'update_order', 'uav_counters', 'anisotropy_bias', 'geometry_indirect_parts', 'geometry_parts', 'geometry_oversize', 'trace_encoders', 'sample_compare', 'sample_compare_1d', 'integer_rare', 'gs_restart', 'atomics_rare', 'rgb32', 'sincos', 'clear_rectangles', 'copy_formats', 'resource_creation', 'view_creation', 'shared_texture_crossprocess', 'shared_buffer_crossprocess', 'shared_mutex_race', 'device_arguments', 'psout', 'device_teardown', 'default_updates', 'default_allocations', 'default_growth', 'bridge_errors', 'planar', 'feature_queries', 'shared_resource', 'shared_release', 'subresource_surface', 'interface_eligibility', 'device_interfaces', 'shader_levels', 'swapchain_buffers', 'initial_data', 'texture1d_initial', 'input_layout', 'streamout_declarations', 'copy_region', 'copy_whole', 'staging_depth', 'timestamp', 'timestamp_clear', 'fullscreen', 'profile', 'queries', 'deferred_release', 'deferred_finish_null', 'state_objects', 'buffer_loads', 'atomic_bounds', 'shared_fence', 'fence_reached', 'fence_event_handles', 'staging_order', 'commandlist_state', 'map_contract', 'state_transitions', 'occlusion_many', 'occlusion_wide', 'streamout', 'streamout_scratch', 'drawauto', 'assembly', 'primitiveid', 'tessellator', 'predication', 'staging', 'state', 'viewports', 'viewport_levels', 'rectangles_many', 'surface', 'indices', 'device', 'constants', 'minlod', 'formats', 'packed', 'garbled', 'null_indices', 'null_stage_indices', 'dynamic_generations', 'ps_writes', 'minmax_filters', 'default_sampler', 'no_vertex_shader', 'integer_folds', 'typeless_casts', 'depth_initial', 'discard_resource', 'target_reuse', 'partial_patch', 'clear_state_streamout', 'slot_ranges', 'tessellation_streamout']
  # without the shader cache, so a test meets the shaders this build makes
  exe = executable('d3d11_' + name, ['d3d11_' + name + '.cpp'] + d3d11_test_sources.get(name, []),
                   dependencies : d3d11_test_deps + d3d11_test_links.get(name, []),
                   cpp_args : d3d11_test_args.get(name, []))
  test('d3d11_' + name, exe, env : ['MULLION_SHADER_CACHE=0'], timeout : 600)
  if name == 'tessellation_streamout'
    test('d3d11_' + name + '_parts', exe, env : ['MULLION_SHADER_CACHE=0', 'MULLION_MAX_MESH_THREADGROUPS=1024'],
         is_parallel : false, timeout : 600)
  endif
endforeach
# mullion.preciseReplaceBlend off
test('d3d11_blending_fast_replace', executable('d3d11_blending_fast_replace', 'd3d11_blending.cpp', dependencies : d3d11_test_deps),
     args : ['fast'], env : ['MULLION_SHADER_CACHE=0', 'MULLION_CONFIG=mullion.preciseReplaceBlend=False'], timeout : 600)

large_draw = executable('d3d11_tessellation_large_draw', 'd3d11_tessellation_large_draw.cpp',
                        dependencies : d3d11_test_deps)
foreach mode : ['direct', 'indirect', 'indexed-indirect', 'mesh-indirect', 'wide', 'wide-indirect']
  suffix = mode == 'direct' ? '' : '_' + mode.replace('-', '_')
  test('d3d11_tessellation_large_draw' + suffix, large_draw, args : [mode], suite : 'timing',
       env : ['MULLION_SHADER_CACHE=0'] + tessellation_budget, is_parallel : false, timeout : 600)
endforeach
# the bias d3d11.samplerLodBias adds: none, a positive and a negative one
sampler_lod_bias = executable('d3d11_sampler_lod_bias', ['d3d11_sampler_lod_bias.cpp'], dependencies : d3d11_test_deps)
foreach run : [['', '0'], ['_positive', '1.5'], ['_negative', '-2']]
  test('d3d11_sampler_lod_bias' + run[0], sampler_lod_bias, args : [run[1]],
       env : ['MULLION_SHADER_CACHE=0'] + (run[1] == '0' ? [] : ['MULLION_CONFIG=d3d11.samplerLodBias=' + run[1]]),
       timeout : 600)
endforeach
if test_d3d12
  on12 = executable('d3d11_on12', 'd3d11_on12.cpp',
                    dependencies : d3d11_test_deps + [cpp.find_library('d3d12')])
foreach part : ['creation', 'wrapped', 'wait', 'unwrap', 'swapchain', 'lifetime', 'ordering', 'teardown', 'longwait', 'dimensions', 'cpu', 'flags', 'aliases', 'predication', 'independent']
    test(part == 'creation' ? 'd3d11_on12' : 'd3d11_on12_' + part, on12, args : [part],
         env : ['MULLION_SHADER_CACHE=0'], timeout : 600)
  endforeach
endif
# no test: the runner's way to see where the threads of a test that outlived its time are
# workloads tests/held.py profiles
executable('d3d11_held', 'd3d11_held.cpp', dependencies : d3d11_test_deps)
# tessellated draws' GPU time, for work on the mesh pipeline that tessellates them
benchmark('d3d11_tessellation_bench',
          executable('d3d11_tessellation_bench', 'd3d11_tessellation_bench.cpp', dependencies : d3d11_test_deps),
          env : ['MULLION_SHADER_CACHE=0'], timeout : 900)
# tests/fuzz.py's harness: runs generated compute shaders and prints what they wrote
executable('d3d11_shader_fuzz', 'd3d11_shader_fuzz.cpp', dependencies : d3d11_test_deps)
executable('where', ['where.cpp'], dependencies : [cpp.find_library('dbghelp')])
# 'window' tests present to a real window
test('d3d11_async_present', executable('d3d11_async_present', 'd3d11_async_present.cpp', dependencies : d3d11_test_deps),
     env : ['MULLION_SHADER_CACHE=0'], suite : 'window', is_parallel : false, timeout : 300)
test('d3d11_xrbias', executable('d3d11_xrbias', ['d3d11_xrbias.cpp'],
     dependencies : d3d11_test_deps + [cpp.find_library('gdi32')]),
     env : ['MULLION_SHADER_CACHE=0'], suite : 'window', timeout : 600)
test('d3d11_swapchain_formats', executable('d3d11_swapchain_formats', ['d3d11_swapchain_formats.cpp'], dependencies : d3d11_test_deps),
     env : ['MULLION_SHADER_CACHE=0'], suite : 'window', timeout : 300)
test('d3d11_swapchain', executable('d3d11_swapchain', ['d3d11_swapchain.cpp'], dependencies : d3d11_test_deps),
     env : ['MULLION_SHADER_CACHE=0'], suite : 'window', timeout : 300)

# Replay sampler switches through a deferred context as well as the immediate path.
test('d3d11_minmax_filters_deferred',
     executable('d3d11_minmax_filters_deferred', 'd3d11_minmax_filters.cpp', dependencies: d3d11_test_deps),
     args: ['deferred'], env: ['MULLION_SHADER_CACHE=0'], timeout: 600)

# MetalFX through Mullion's own context extension (src/d3d11/d3d11_interfaces.hpp)
test('d3d11_metalfx', executable('d3d11_metalfx', 'd3d11_metalfx.cpp', dependencies : d3d11_test_deps,
                                 include_directories : include_directories('../../src/util')),
     env : ['MULLION_SHADER_CACHE=0'], timeout : 600)
# imports no Direct3D DLL, so its FreeLibrary is the last reference to d3d11.dll
test('d3d11_unload', executable('d3d11_unload', 'd3d11_unload.cpp'), env : ['MULLION_SHADER_CACHE=0'], timeout : 300)
# 'timing' tests measure time, so run alone
test('d3d11_idle_residency', executable('d3d11_idle_residency', 'd3d11_idle_residency.cpp', dependencies : d3d11_test_deps),
     env : ['MULLION_SHADER_CACHE=0'], suite : 'timing', is_parallel : false, timeout : 300)
