subdir('util')
subdir('airconv')

if not mullion_crossbuild
subdir('nativemetal')
else
subdir('winemetal')
endif

subdir('mullion')
subdir('dxgi')
subdir('d3d11')
subdir('d3d10')

if mullion_crossbuild and get_option('enable_d3d9')
subdir('d3d9')
endif

# the i386 guest uses the ARM host's Unix bridge. D3D12 descriptor handles and the NV DLLs require 64 bits.
if wow64
  subdir_done()
endif

if get_option('enable_d3d12')
subdir('d3d12')
endif

if get_option('enable_nvapi')
subdir('nvapi')
endif

if get_option('enable_nvngx')
subdir('nvngx')
endif