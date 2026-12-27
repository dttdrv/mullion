# perf_probe.py runs these benchmarks separately from the functional tests
if is_variable('d3d9_dep')
  executable('d3d9_perf_probe', 'd3d9_perf_probe.cpp', dependencies: d3d9_test_deps)
endif
if test_d3d12
  executable('d3d12_perf_probe', 'd3d12_perf_probe.cpp', dependencies: d3d12_test_deps + [cpp.find_library('user32')])
endif
executable('d3d11_perf_probe', 'd3d11_perf_probe.cpp',
           dependencies: [cpp.find_library('d3d11'), cpp.find_library('dxgi'), cpp.find_library('d3dcompiler_47'),
                         cpp.find_library('user32')])
