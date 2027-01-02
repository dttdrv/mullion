d3d12_test_deps = [ cpp.find_library('d3d12'), cpp.find_library('d3dcompiler_47'), cpp.find_library('dxgi'), cpp.find_library('psapi') ]
# 'window' tests present to a real window: through a Metal view where winemac.drv exports it, through GDI elsewhere
# a test runs through both shader front ends, or the one its third field names when the other cannot express it
# the sources a test has beside its own
d3d12_test_sources = { 'd3d12_tessellator': files('../reference/reference.cpp'),
                       'd3d12_tessellation_payload': files('../reference/reference.cpp'),
                       'd3d12_tessellation_streamout': files('../reference/reference.cpp'),
                       'd3d12_library': files('../../src/util/sha1/sha1_util.cpp', '../../src/util/sha1/sha1.c'),
                       'd3d12_shadercache': files('../../src/util/sha1/sha1_util.cpp', '../../src/util/sha1/sha1.c') }
adapters = executable('d3d12_adapters', 'd3d12_adapters.cpp', dependencies: d3d12_test_deps)
foreach front_end : ['dxil', 'dxbc']
  test('d3d12_adapters_' + front_end, adapters, args: [front_end], timeout: 600)
endforeach
exe = executable('d3d12_indirect_memory', ['d3d12_indirect_memory.cpp'], dependencies: d3d12_test_deps)
test('d3d12_indirect_memory_dxbc', exe, args: ['dxbc'], timeout: 600)
# workloads tests/held.py profiles
executable('d3d12_held', 'd3d12_held.cpp', dependencies: d3d12_test_deps)
# runs tests/flight.py reads the flight recorder's dumps of
executable('d3d12_flight', 'd3d12_flight.cpp', dependencies: d3d12_test_deps + [cpp.find_library('d3d11')])
# links no Mullion DLL: it loads winemetal.dll and frees it (tests/flight.py, unloaded)
executable('d3d12_flight_unload', 'd3d12_flight_unload.cpp')
exe = executable('d3d12_d3d11on12', ['d3d12_d3d11on12.cpp'], dependencies: d3d12_test_deps + [cpp.find_library('d3d11')])
test('d3d12_d3d11on12', exe, timeout: 600)
# reads launchd's names, which every test that shares objects changes, so it runs alone
exe = executable('d3d12_shared_names', ['d3d12_shared_names.cpp'], dependencies: d3d12_test_deps + [cpp.find_library('d3d11')])
test('d3d12_shared_names', exe, is_parallel: false, timeout: 600)
exe = executable('d3d12_descriptor_memory', ['d3d12_descriptor_memory.cpp'], dependencies: d3d12_test_deps)
test('d3d12_descriptor_memory_dxbc', exe, args: ['dxbc'], timeout: 600)
# a GPU capture of a frame, which Metal takes only with MTL_CAPTURE_ENABLED in the process's environment
exe = executable('d3d12_capture', ['d3d12_capture.cpp'], dependencies: d3d12_test_deps)
# a process that may be captured encodes on one thread unless it is told a number: the test's passes are each
# encoded on a thread of its own
test('d3d12_capture', exe, env: ['MTL_CAPTURE_ENABLED=1', 'MULLION_D3D12_PARALLEL_COMMANDS=1', 'MULLION_D3D12_ENCODE_THREADS=2'],
     suite: 'window', timeout: 300)
exe = executable('d3d12_capture_release', ['d3d12_capture_release.cpp'], dependencies: d3d12_test_deps)
test('d3d12_capture_release', exe, env: ['MTL_CAPTURE_ENABLED=1'], suite: 'window', timeout: 300)
exe = executable('d3d12_async_present', 'd3d12_async_present.cpp', dependencies: d3d12_test_deps)
test('d3d12_async_present', exe, suite: 'window', is_parallel: false, timeout: 300)
# MetalFX through Mullion's own command list extension (src/d3d12/d3d12_interfaces.hpp)
exe = executable('d3d12_metalfx', ['d3d12_metalfx.cpp'], dependencies: d3d12_test_deps,
                 include_directories: include_directories('../../src/util'))
# and through Mullion's NGX core where the build has it, which loads with NVEXT on only
test('d3d12_metalfx', exe, args: get_option('enable_nvngx') ? ['ngx'] : [],
     env: get_option('enable_nvngx') ? ['MULLION_ENABLE_NVEXT=1'] : [], timeout: 600)
# with motion vectors at the output resolution brought to the input's by Mullion where MetalFX would read them
test('d3d12_metalfx_downscaled', exe, args: ['downscaled'], timeout: 600)
# with the temporal scaler made ready on a thread of its own, as a game has it
test('d3d12_metalfx_warm', exe, args: ['warm'], timeout: 600)
# custom heap properties by the architecture the device reports
exe = executable('d3d12_heap_pools', ['d3d12_heap_pools.cpp'], dependencies: d3d12_test_deps)
test('d3d12_heap_pools', exe, timeout: 600)
exe = executable('d3d12_trace_log', ['d3d12_trace_log.cpp'], dependencies: d3d12_test_deps + [cpp.find_library('d3d11')])
test('d3d12_trace_log', exe, timeout: 600)
exe = executable('d3d12_tiled4', ['d3d12_tiled4.cpp'], dependencies: d3d12_test_deps)
test('d3d12_tiled4', exe, timeout: 600)
exe = executable('d3d12_copy_memory', ['d3d12_copy_memory.cpp'], dependencies: d3d12_test_deps)
test('d3d12_copy_memory_dxbc', exe, args: ['dxbc'], timeout: 600)
exe = executable('d3d12_shader_parse_memory', ['d3d12_shader_parse_memory.cpp'], dependencies: d3d12_test_deps)
test('d3d12_shader_parse_memory_dxbc', exe, args: ['dxbc'], timeout: 600)
# the memory saver (MULLION_LOSSY_TEXTURES=1), which the test sets itself, and the size and contents without it
exe = executable('d3d12_lossy_textures', ['d3d12_lossy_textures.cpp'], dependencies: d3d12_test_deps + [winemetal_dep])
test('d3d12_lossy_textures', exe, timeout: 600)
test('d3d12_lossy_textures_lossless', exe, args: ['lossless'], timeout: 600)
exe = executable('d3d12_archive_memory', ['d3d12_archive_memory.cpp'], dependencies: d3d12_test_deps)
# an object freed as a zombie keeps its memory, and the test measures what is freed
test('d3d12_archive_memory_dxil', exe, args: ['dxil'], env: ['NSZombieEnabled=NO'], timeout: 600)
exe = executable('d3d12_xrbias', ['d3d12_xrbias.cpp'], dependencies: d3d12_test_deps)
foreach front_end : ['dxil', 'dxbc']
  test('d3d12_xrbias_' + front_end, exe, args: [ front_end ], suite: 'window', timeout: 600)
endforeach
# Keep live-state sharing independent of the cross-device binary archive tests.
exe = executable('d3d12_live_pipelines', 'd3d12_live_pipelines.cpp', dependencies: d3d12_test_deps)
foreach front_end : ['dxil', 'dxbc']
  test('d3d12_live_pipelines_' + front_end, exe, args: [front_end])
endforeach
exe = executable('d3d12_compile_priority', 'd3d12_compile_priority.cpp',
                 dependencies: d3d12_test_deps + [mullion_dep, util_dep, winemetal_dep])
test('d3d12_compile_priority', exe, suite: 'timing', is_parallel: false)
# mullion.preciseReplaceBlend off
exe = executable('d3d12_blending_fast_replace', ['d3d12_blending.cpp'], dependencies: d3d12_test_deps)
foreach front_end : ['dxil', 'dxbc']
  test('d3d12_blending_fast_replace_' + front_end, exe, args: [front_end, 'fast'],
       env: ['MULLION_CONFIG=mullion.preciseReplaceBlend=False'], timeout: 600)
endforeach
# the bias d3d12.samplerLodBias adds: none, a positive and a negative one
exe = executable('d3d12_sampler_lod_bias', ['d3d12_sampler_lod_bias.cpp'], dependencies: d3d12_test_deps)
foreach front_end : ['dxil', 'dxbc']
  foreach run : [['', '0'], ['_positive', '1.5'], ['_negative', '-2']]
    test('d3d12_sampler_lod_bias' + run[0] + '_' + front_end, exe, args: [front_end, run[1]],
         env: run[1] == '0' ? [] : ['MULLION_CONFIG=d3d12.samplerLodBias=' + run[1]], timeout: 600)
  endforeach
endforeach
foreach t : [['d3d12_sdk_configuration', []], ['d3d12_resolve_repeats', []], ['d3d12_clip_distance', ['timing']], ['d3d12_archive_samplers', []], ['d3d12_archive_files', []], ['d3d12_metal4_passes', []], ['d3d12_atomic64_forms', [], ['dxil']], ['d3d12_blending', []], ['d3d12_cull_mesh', []], ['d3d12_cull_distance', []], ['d3d12_block_values', []], ['d3d12_buffer_description', []], ['d3d12_placement', []], ['d3d12_small_placement', [], ['dxil']], ['d3d12_buffer_regions', []], ['d3d12_buffer_stores', [], ['dxil']], ['d3d12_depth_copy', []], ['d3d12_depth_formats', []], ['d3d12_depth_stencil', []], ['d3d12_descriptor_ranges', []], ['d3d12_device_removal', []], ['d3d12_dxbc_arithmetic', [], ['dxbc']], ['d3d12_dxbc_calls', [], ['dxbc']], ['d3d12_footprints', []], ['d3d12_format_blend', []], ['d3d12_format_cpu', []], ['d3d12_format_logic', []], ['d3d12_format_msaa', []], ['d3d12_format_values', []], ['d3d12_format_vertices', []], ['d3d12_gather', []], ['d3d12_ia_patches', []], ['d3d12_indirect_roots', []], ['d3d12_indirect_state', []], ['d3d12_isnormal', [], ['dxil']], ['d3d12_dxil_converted', [], ['dxil']], ['d3d12_logic', []], ['d3d12_objects', []], ['d3d12_om_order', []], ['d3d12_packed', [], ['dxil']], ['d3d12_raster', []], ['d3d12_raster_bias', []], ['d3d12_raster_samples', []], ['d3d12_residency_api', []], ['d3d12_resource_map', []], ['d3d12_root_constants', []], ['d3d12_root_limits', []], ['d3d12_root_ranges', []], ['d3d12_sample_mask', []], ['d3d12_sample_positions', []], ['d3d12_shader_groups', []], ['d3d12_streamout_indirect', []], ['d3d12_swapchain_rendering', ['window']], ['d3d12_vertex_formats', []], ['d3d12_wave_helpers', [], ['dxil']], ['d3d12_wave_size', [], ['dxil']], ['d3d12_wave_types', [], ['dxil']], ['d3d12_sm67', [], ['dxil']], ['d3d12_conservative', []], ['d3d12_conservative_hull', []], ['d3d12_pipeline_formats', []], ['d3d12_pipeline_acceptance', []], ['d3d12_query_validation', []], ['d3d12_geometry_oversize', []], ['d3d12_startup', []], ['d3d12_sampler_slots', []], ['d3d12_sampler_anisotropy', []], ['d3d12_anisotropy_bias', []], ['d3d12_groupsync', []], ['d3d12_custom_readback', []], ['d3d12_frac', []], ['d3d12_pixel_math', []], ['d3d12_atomic64_parts', [], ['dxil']], ['d3d12_view_types', []], ['d3d12_indirect_many', []], ['d3d12_indirect_shared', []], ['d3d12_indirect_sprites', []], ['d3d12_commandlist8', []], ['d3d12_queued_present', []], ['d3d12_present_latency', ['window']], ['d3d12_statistics_heap', []], ['d3d12_shader_flags', []], ['d3d12_atomic64_fallback', [], ['dxil']], ['d3d12_atomic64_split', [], ['dxil']], ['d3d12_minmax', []], ['d3d12_wave_float', [], ['dxil']], ['d3d12_fmad', []], ['d3d12_precise_sqrt', []], ['d3d12_rgb32', []], ['d3d12_clear_rectangles', []], ['d3d12_clear_values', []], ['d3d12_clear_uav_bits', [], ['dxil']], ['d3d12_clear_folds', []], ['d3d12_clear_threads', []], ['d3d12_clear_uav_far', [], ['dxbc']], ['d3d12_copy_runs', [], ['dxil']], ['d3d12_double_ops', []], ['d3d12_view_threads', []], ['d3d12_alias_submissions', []], ['d3d12_view_instance_mask', []], ['d3d12_view_instancing', []], ['d3d12_uav_casts', []], ['d3d12_attachments', []], ['d3d12_copy_formats', []], ['d3d12_destruction', []], ['d3d12_heap_import', []], ['d3d12_library', []], ['d3d12_ray_exports', [], ['dxil']], ['d3d12_root_versions', []], ['d3d12_root_signature_references', []], ['d3d12_sparse_remap', []], ['d3d12_psout', []], ['d3d12_shared_fence', []], ['d3d12_shared_texture', [], ['dxil']], ['d3d12_fence_release', []], ['d3d12_resource_interfaces', []], ['d3d12_planar', []], ['d3d12_feature_queries', []], ['d3d12_embedded', []], ['d3d12_stream_defaults', []], ['d3d12_cbuffer_layout', []], ['d3d12_rov_root', []], ['d3d12_integer_blending', []], ['d3d12_state_validation', [], ['dxil']], ['d3d12_swapchain_refs', []], ['d3d12_swapchain_creation', []], ['d3d12_sample_residency', []], ['d3d12_denorm', []], ['d3d12_recording_failure', []], ['d3d12_view_min_lod', []], ['d3d12_view_formats', []], ['d3d12_release_in_flight', [], ['dxil']], ['d3d12_allocator_reset_in_flight', []], ['d3d12_heap_release_in_flight', []], ['d3d12_validation', []], ['d3d12_swapchain_fullscreen', ['window']], ['d3d12_buffer_loads', []], ['d3d12_profile', ['timing']], ['d3d12_idle_residency', ['timing']], ['d3d12_shadercache', []], ['d3d12_pipeline_times', []], ['d3d12_sampling', []], ['d3d12_compute', []], ['d3d12_dispatch_order', []], ['d3d12_resources', []], ['d3d12_math', []], ['d3d12_msaa', []], ['d3d12_msaa8', []], ['d3d12_features', []], ['d3d12_obligations', []], ['d3d12_sizes', []], ['d3d12_queues', []], ['d3d12_queue_turns', []], ['d3d12_submission', []], ['d3d12_persistent', []], ['d3d12_residency', []], ['d3d12_together', []], ['d3d12_together_size', []], ['d3d12_fetch', []], ['d3d12_parts', []], ['d3d12_corpus', []], ['d3d12_operations', []], ['d3d12_precache', []], ['d3d12_garbled', []], ['d3d12_bytecode_length', []], ['d3d12_mipchain', []], ['d3d12_layers', []], ['d3d12_groupshared', []], ['d3d12_groupleader', []], ['d3d12_coherent_textures', []], ['d3d12_wavegroups', [], ['dxil']], ['d3d12_later', []], ['d3d12_indirect', []], ['d3d12_sample_status', []], ['d3d12_sample_filter', []], ['d3d12_indirect_draw', []], ['d3d12_indirect_written', []], ['d3d12_indirect_frames', []], ['d3d12_steady', []], ['d3d12_released', []], ['d3d12_released_memory', []], ['d3d12_bounds', []], ['d3d12_texture_bounds', []], ['d3d12_instances', []], ['d3d12_atomic64_pixels', [], ['dxil']], ['d3d12_reads', []], ['d3d12_indirect_vertices', []], ['d3d12_barrier', []], ['d3d12_split_barrier', []], ['d3d12_ignore_failed_pipelines', [], ['dxil']], ['d3d12_fences', []], ['d3d12_wave', [], ['dxil']], ['d3d12_heap', [], ['dxil']], ['d3d12_sm66', [], ['dxil']], ['d3d12_quads', [], ['dxil']], ['d3d12_half', [], ['dxil']], ['d3d12_levels', []], ['d3d12_viewports', []], ['d3d12_viewport_reach', []], ['d3d12_texel_reach', []], ['d3d12_rectangles_many', []], ['d3d12_queries', []], ['d3d12_render_pass', []], ['d3d12_depth_unbound', []], ['d3d12_pass_pipelines', []], ['d3d12_depth_bias_dynamic', []], ['d3d12_root_cover', []], ['d3d12_pipeline_statistics', []], ['d3d12_occlusion_far', []], ['d3d12_occlusion_many', []], ['d3d12_occlusion_wide', []], ['d3d12_occlusion_passes', []], ['d3d12_occlusion_replay', []], ['d3d12_occlusion_resolves', []], ['d3d12_frames', []], ['d3d12_indirect_start', []], ['d3d12_indirect_extras', []], ['d3d12_indirect_stride', []], ['d3d12_streamout_arguments', []], ['d3d12_recorded', []], ['d3d12_predication', []], ['d3d12_predication_long', []], ['d3d12_cached', []], ['d3d12_shared_shaders', []], ['d3d12_resolve', []], ['d3d12_resolve_samples', []], ['d3d12_tiled', []], ['d3d12_tiled3d', []], ['d3d12_tiled_formats', [], ['dxil']], ['d3d12_bundle', []], ['d3d12_bundle_queries', []], ['d3d12_recording', []], ['d3d12_loader', []], ['d3d12_copytiles', []], ['d3d12_depthbounds', []], ['d3d12_depthbounds_samples', []], ['d3d12_pass_overlap', []], ['d3d12_late_vertices', []], ['d3d12_list_overlap', []], ['d3d12_list_join', []], ['d3d12_vrs', []], ['d3d12_vrs_discard', []], ['d3d12_tilemap', []], ['d3d12_tile_unmap', []], ['d3d12_border', []], ['d3d12_border_pipelines', []], ['d3d12_sampler_pipelines', []], ['d3d12_late_samplers', []], ['d3d12_tessellation', []], ['d3d12_patches', []], ['d3d12_tessellator', []], ['d3d12_tessellation_payload', []], ['d3d12_tessellation_streamout', []], ['d3d12_tessellation_streamout_payload', []], ['d3d12_tessellation_depth_bounds', []], ['d3d12_tessellation_large_draw', ['timing']], ['d3d12_tessellation_mesh_output', ['timing']], ['d3d12_patch_ids', []], ['d3d12_atomic64', [], ['dxil']], ['d3d12_visibility', [], ['dxil']], ['d3d12_geometry', []], ['d3d12_streamout', []], ['d3d12_streamout_writes', []], ['d3d12_streamout_fixed', []], ['d3d12_assembly', []], ['d3d12_primitiveid', []], ['d3d12_draws', []], ['d3d12_copies', []], ['d3d12_wide', []], ['d3d12_mesh', [], ['dxil']], ['d3d12_indirect_mesh_roots', [], ['dxil']], ['d3d12_meshout', [], ['dxil']], ['d3d12_mesh_groups', ['timing'], ['dxil']], ['d3d12_varyings', []], ['d3d12_feedback', [], ['dxil']], ['d3d12_feedback_lanes', [], ['dxil']], ['d3d12_rayquery', [], ['dxil']], ['d3d12_raytracing', [], ['dxil']], ['d3d12_ray_generation', [], ['dxil']], ['d3d12_ray_shader_kinds', [], ['dxil']], ['d3d12_present', ['window']], ['d3d12_video', ['window']], ['d3d12_presented', ['window']], ['d3d12_swapchain', ['window']], ['d3d12_child', ['window']], ['d3d12_ps_writes', []], ['d3d12_minmax_filters', []], ['d3d12_load_order', []], ['d3d12_ray_local_only', [], ['dxil']], ['d3d12_ray_bundle', [], ['dxil']], ['d3d12_integer_division', []], ['d3d12_barrier_arrays', []], ['d3d12_tiling_untiled', [], ['dxil']], ['d3d12_target_array_rest', [], ['dxil']], ['d3d12_refused_views', []], ['d3d12_heap_out_of_memory', [], ['dxil']], ['d3d12_placed_heap_released', []], ['d3d12_dsv_unknown_format', []], ['d3d12_device_singleton', []], ['d3d12_sample_mask_depth', []], ['d3d12_coverage_blend', []], ['d3d12_vertex_buffer_slots', []], ['d3d12_geometry_limit', []], ['d3d12_sampler_table_lod', []], ['d3d12_sample_branch_merge', []], ['d3d12_clear_arguments', []], ['d3d12_recording_passes', []], ['d3d12_view_texels', []], ['d3d12_ray_shared_edge', [], ['dxil']], ['d3d12_markers', []], ['d3d12_completion', []], ['d3d12_completion_buffers', []], ['d3d12_indirect_allocators', []], ['d3d12_alias_enhanced', []], ['d3d12_alias_chain', []], ['d3d12_alias_open_pass', []], ['d3d12_shared_fence_value', []], ['d3d12_shared_fence_waits', []], ['d3d12_shared_fence_teardown', []], ['d3d12_sample_compare_1d', []], ['d3d12_sample_nan', []], ['d3d12_fence_event_handles', []], ['d3d12_float_atomics', [], ['dxil']], ['d3d12_viewport_index', []], ['d3d12_depthbounds_queries', []], ['d3d12_streamout_reset', []], ['d3d12_streamout_queries', []], ['d3d12_view_kinds', [], ['dxbc']], ['d3d12_raytracing_off', []], ['d3d12_pipeline_sharing', []], ['d3d12_archive_draw', []], ['d3d12_pipeline_memory', []], ['d3d12_archive_folders', [], ['dxil']], ['d3d12_archive_versions', [], ['dxil']], ['d3d12_replay_references', [], ['dxil']], ['d3d12_specialized_references', []], ['d3d12_deferred_pipelines', []], ['d3d12_sparse_tail', []], ['d3d12_device15', [], ['dxil']], ['d3d12_null_bindings', []], ['d3d12_root_passes', []], ['d3d12_wave_size_range', [], ['dxil']], ['d3d12_sm68', [], ['dxil']], ['d3d12_discard', []], ['d3d12_target_reuse', []], ['d3d12_copy_timestamps', [], ['dxil']], ['d3d12_statistics_draws', []], ['d3d12_alias_imported', []], ['d3d12_query_reruns', []], ['d3d12_query_lists', []], ['d3d12_query_memory', []], ['d3d12_device12', []], ['d3d12_streamout_alone_large', []], ['d3d12_query_cpu_resolve', []], ['d3d12_timestamp_queues', []], ['d3d12_ray_dispatch_limit', [], ['dxil']], ['d3d12_integer_sampling', [], ['dxil']], ['d3d12_writable_msaa', [], ['dxil']], ['d3d12_block_casts', []], ['d3d12_reserved_block_casts', []], ['d3d12_castable_formats', []], ['d3d12_alias_srgb', []], ['d3d12_render_pass_validation', []], ['d3d12_drawable_profile', ['window'], ['dxil']], ['d3d12_replay_memory', []]]
  exe = executable(t[0], [t[0] + '.cpp'] + d3d12_test_sources.get(t[0], []), dependencies: d3d12_test_deps +
                   (t[0] in ['d3d12_swapchain_fullscreen', 'd3d12_shared_fence', 'd3d12_shared_fence_teardown', 'd3d12_shared_texture'] ? [cpp.find_library('d3d11')] : []))
  foreach front_end : t.get(2, ['dxil', 'dxbc'])
    test(t[0] + '_' + front_end, exe, args: [ front_end ], suite: t[1], is_parallel: 'timing' not in t[1],
         timeout: 600)
    if t[0] == 'd3d12_persistent'
      test(t[0] + '_allocate_' + front_end, exe, args: [front_end, 'ALLOCATE=1'], timeout: 600)
    endif
    if t[0] == 'd3d12_sample_residency'
      test(t[0] + '_array_' + front_end, exe, args: [front_end, 'array'], timeout: 600)
    endif
    if t[0] == 'd3d12_residency'
      # More per-thread state across barriers can reduce the number of groups that progress together.
      test(t[0] + '_live_' + front_end, exe, args: [front_end, 'LIVE=96', 'GROUPS=512'],
           suite: t[1], is_parallel: false, timeout: 600)
    endif
    # the window shows the same when MetalFX upscales the shown buffer (d3d12.metalSpatialUpscale)
    if t[0] == 'd3d12_presented' and front_end == 'dxil'
      test(t[0] + '_metalfx', exe, args: [front_end], env: ['MULLION_METALFX_SPATIAL_SWAPCHAIN=1'], suite: t[1],
           timeout: 600)
    endif
    if t[0] == 'd3d12_tessellation_streamout'
      test(t[0] + '_parts_' + front_end, exe, args: [front_end], env: ['MULLION_MAX_MESH_THREADGROUPS=1024'],
           suite: t[1], is_parallel: false, timeout: 600)
    endif
    if t[0] == 'd3d12_tessellation_mesh_output'
      test(t[0] + '_wide_' + front_end, exe, args: [front_end, 'wide'], env: tessellation_budget,
           suite: t[1], is_parallel: false, timeout: 600)
    endif
    if t[0] in ['d3d12_tessellation_large_draw', 'd3d12_tessellation_mesh_output']
      variant = t[0] == 'd3d12_tessellation_large_draw' ? 'indexed-indirect' : 'wide-indirect'
      foreach mode : ['indirect', variant]
        test(t[0] + '_' + mode.replace('-', '_') + '_' + front_end, exe, args: [front_end, mode],
             env: tessellation_budget, suite: t[1], is_parallel: false, timeout: 600)
      endforeach
    endif
    if t[0] == 'd3d12_tessellation_large_draw'
      test(t[0] + '_indexed_' + front_end, exe, args: [front_end, 'indexed'], suite: t[1], is_parallel: false,
           timeout: 600)
    endif
    if t[0] == 'd3d12_streamout_arguments'
      test(t[0] + '_zero_' + front_end, exe, args: [front_end, 'zero'], timeout: 600)
      test(t[0] + '_predicated_' + front_end, exe, args: [front_end, 'predicated'], timeout: 600)
      benchmark(t[0] + '_' + front_end, exe, args: [front_end, 'bench'], timeout: 600)
    endif
    if t[0] == 'd3d12_raster_bias'
      test(t[0] + '_views_' + front_end, exe, args: [front_end, 'views'], timeout: 600)
    endif
    if t[0] == 'd3d12_cull_distance'
      benchmark(t[0] + '_' + front_end, exe, args: [front_end, 'bench'], timeout: 900)
    endif
    if t[0] == 'd3d12_cull_mesh'
      benchmark(t[0] + '_' + front_end, exe, args: [front_end, 'bench'], timeout: 900)
    endif
    if t[0] == 'd3d12_pass_overlap'
      benchmark(t[0] + '_' + front_end, exe, args: [front_end, 'bench'], timeout: 600)
      benchmark(t[0] + '_mixed_' + front_end, exe, args: [front_end, 'bench-mixed'], timeout: 600)
    endif
    if t[0] == 'd3d12_list_overlap' or t[0] == 'd3d12_list_join'
      benchmark(t[0] + '_' + front_end, exe, args: [front_end, 'bench'], timeout: 600)
    endif
    if t[0] == 'd3d12_indirect'
      test(t[0] + '_zero_' + front_end, exe, args: [front_end, 'zero'], timeout: 600)
    endif
  endforeach
endforeach
# DLSS's statistics, against what MetalFX's scaler of a feature's sizes takes, through Mullion's NGX core where the
# build has it, which loads with NVEXT on only
if get_option('enable_nvngx')
  exe = executable('d3d12_ngx_stats', ['d3d12_ngx_stats.cpp'], dependencies: d3d12_test_deps,
                   include_directories: include_directories('../../src/util'))
  test('d3d12_ngx_stats', exe, env: ['MULLION_ENABLE_NVEXT=1'], timeout: 600)
endif
