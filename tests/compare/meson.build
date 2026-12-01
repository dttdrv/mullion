# the cases compare.py runs on Mullion, in a Wine, and on D3DMetal through d3dmetal-native: one source for both. both
# builds return aggregates from COM methods through a pointer, as D3DMetal does
compare_args = ['-DWIDL_EXPLICIT_AGGREGATE_RETURNS=1']
executable('compare', 'compare.cpp', cpp_args : compare_args, override_options : ['cpp_std=c++20'],
           include_directories : include_directories('..'))
# D3DMetal is x86_64 alone, and its COM methods take the Microsoft calling convention: the macOS program compiles with
# the Windows headers of d3dmetal-native, which say so
d3dmetal_native = get_option('d3dmetal_native')
if d3dmetal_native != '' and cpu_family == 'x86_64'
  executable('compare-native', 'compare.cpp', native : true, override_options : ['cpp_std=c++20'],
             cpp_args : compare_args + ['-Wno-missing-field-initializers'],
             include_directories : include_directories('..', d3dmetal_native / 'include/native/windows',
                                                       d3dmetal_native / 'include/native/directx'))
endif
# loaded into both sides of a case to see their Metal work alike (compare.py): a library of the machine the tests run as
shared_library('metal_spy', 'metal_spy.c', native : true, c_args : ['-ObjC'],
               link_args : ['-framework', 'Metal', '-framework', 'Foundation'])
