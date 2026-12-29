# each test checks one contract of DXGI; see the comment at the top of each file
dxgi_test_deps = [cpp.find_library('dxgi'), cpp.find_library('d3d12'), cpp.find_library('d3d11'), cpp.find_library('d3d10'), cpp.find_library('d3dcompiler_47')]
dxgi_adapter = executable('dxgi_adapter', ['dxgi_adapter.cpp'], dependencies : dxgi_test_deps)
test('dxgi_adapter', dxgi_adapter, timeout : 300)
# with a vendor from the configuration: Apple's own
test('dxgi_adapter_vendor', dxgi_adapter, args : ['-', '106b'], timeout : 300)
# NVIDIA's, whose driver number applications read from the driver version
test('dxgi_adapter_nvidia', dxgi_adapter, args : ['-', '10de'], timeout : 300)
# and over a configuration file whose last section is another executable's
test('dxgi_adapter_vendor_file', dxgi_adapter, args : ['-', '106b', '-'], timeout : 300)
test('dxgi_adapter_memory', dxgi_adapter, args : ['-', '1002', 'no-file', '256'], timeout : 300)
# the vendor, device, subsystem and revision, by default and from the configuration
test('dxgi_adapter_identity', executable('dxgi_adapter_identity', ['dxgi_adapter_identity.cpp'], dependencies : dxgi_test_deps),
     timeout : 300)
# times its calls against the display's refresh, so it runs alone
test('dxgi_vblank', executable('dxgi_vblank', ['dxgi_vblank.cpp'], dependencies : dxgi_test_deps),
     suite : 'timing', is_parallel : false, timeout : 300)
# times frames of each sync interval against each other, in a window and after full screen, so it runs alone
test('dxgi_sync_interval', executable('dxgi_sync_interval', ['dxgi_sync_interval.cpp'], dependencies : dxgi_test_deps),
     suite : 'timing', is_parallel : false, timeout : 300)
# the prefix's trust in the NGX core's certificate, and where NGX finds the core (nvngx.dll where the build has it)
test('dxgi_ngx_trust', executable('dxgi_ngx_trust', ['dxgi_ngx_trust.cpp'], dependencies : dxgi_test_deps + [cpp.find_library('crypt32')]),
     args : get_option('enable_nvngx') ? ['ngx'] : [], is_parallel : false, timeout : 300)
# which generation the router answers, the error a refusal gives, and that refusing one generation does not
# refuse the layer another of this build's generations draws over (tests/host/router.cpp holds the rules themselves)
test('dxgi_router', executable('dxgi_router', ['dxgi_router.cpp'],
                               dependencies : dxgi_test_deps + [cpp.find_library('d3d11')]),
     is_parallel : false, timeout : 300)
# these present to a real window
foreach name : ['buffers', 'color_space', 'composition', 'factory', 'formats', 'gamma', 'latency', 'object', 'output', 'present', 'present_regions', 'replace', 'resize_queues', 'resize_views', 'swapchain_flags']
  test('dxgi_' + name, executable('dxgi_' + name, ['dxgi_' + name + '.cpp'], dependencies : dxgi_test_deps),
       suite : 'window', timeout : 300)
endforeach
