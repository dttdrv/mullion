# dttdrv/mullion#160's Direct3D 9 tests (OmniTroid), run against this front end: named d3d9_omni_*
lib_d3d9_omni = cpp.find_library('d3d9')
lib_d3dcompiler_omni = cpp.find_library('d3dcompiler_47')
foreach t : [['readback', []], ['resources', []], ['draw', [lib_d3dcompiler_omni]], ['states', [lib_d3dcompiler_omni]],
             ['fixed_function', [lib_d3dcompiler_omni]], ['present', []], ['queries', []], ['state_blocks', []],
             ['ps1', []], ['stretch', []], ['misc', []]]
  test('d3d9_omni_' + t[0], executable('d3d9_omni_' + t[0], ['d3d9_' + t[0] + '.cpp'], dependencies : [lib_d3d9_omni] + t[1],
                                       link_args : ['-mwindows']),
       suite : 'window', timeout : 300)
endforeach
