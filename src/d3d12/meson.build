d3d12 = get_option('d3d12')
d3d12_header = cc.check_header('d3d12.h', required: false)
d3d12_headers_extra = [
  cc.check_header('d3d12sdklayers.h', required: d3d12),
  cc.check_header('dxgi1_6.h', required: d3d12),
]
spirv_cross_d3d12 = dependency('spirv-cross-c-shared',
  version: '>=0.29.0', required: false)
if not spirv_cross_d3d12.found()
  # Upstream SPIRV-Cross installs this CMake package name on Windows. Prefer
  # the imported target because it carries both the import library and its
  # non-standard `include/spirv_cross` header directory.
  spirv_cross_d3d12 = dependency('spirv_cross_c_shared', method: 'cmake',
    modules: ['spirv-cross-c-shared'], required: false)
endif
if not spirv_cross_d3d12.found() and host_machine.system() == 'windows'
  # Meson's CMake probe can fail before it has discovered the clang-cl/MSVC
  # compiler state. Fall back to the standard SPIRV-Cross install layout below
  # every configured CMake prefix, preserving both link and include metadata.
  fs = import('fs')
  foreach prefix : get_option('cmake_prefix_path')
    header_dir = prefix / 'include' / 'spirv_cross'
    if fs.is_file(header_dir / 'spirv_cross_c.h')
      spirv_cross_lib = cc.find_library('spirv-cross-c-shared',
        dirs: [prefix / 'lib'], required: false)
      if spirv_cross_lib.found()
        spirv_cross_candidate = declare_dependency(
          dependencies: spirv_cross_lib,
          include_directories: include_directories(header_dir, is_system: true))
        if cc.compiles('''
            #include <spirv_cross_c.h>
            #if SPVC_C_API_VERSION_MAJOR == 0 && SPVC_C_API_VERSION_MINOR < 29
            #error SPIRV-Cross 0.29.0 or newer is required
            #endif
            int main(void) { return 0; }
          ''', dependencies: spirv_cross_candidate,
          name: 'SPIRV-Cross CMake-prefix fallback >=0.29.0')
          spirv_cross_d3d12 = spirv_cross_candidate
          break
        endif
      endif
    endif
  endforeach
endif
if not spirv_cross_d3d12.found() and host_machine.system() == 'windows'
  # A normal MSVC installation does not provide pkg-config, and Meson's CMake
  # dependency probe is not reliable with every clang-cl/CMake combination.
  # Accept the standard import library when the SDK headers are discoverable,
  # while still enforcing the minimum C API version used by this backend.
  spirv_cross_lib = cc.find_library('spirv-cross-c-shared', required: false)
  if spirv_cross_lib.found() and cc.compiles('''
      #include <spirv_cross_c.h>
      #if SPVC_C_API_VERSION_MAJOR == 0 && SPVC_C_API_VERSION_MINOR < 29
      #error SPIRV-Cross 0.29.0 or newer is required
      #endif
      int main(void) { return 0; }
    ''', dependencies: spirv_cross_lib, name: 'SPIRV-Cross C API >= 0.29.0')
    spirv_cross_d3d12 = spirv_cross_lib
  endif
endif
if not spirv_cross_d3d12.found()
  # Repeat the preferred probe with the user's requested feature state so an
  # enabled D3D12 build reports a hard dependency error here.
  spirv_cross_d3d12 = dependency('spirv_cross_c_shared', method: 'cmake',
    modules: ['spirv-cross-c-shared'], required: d3d12)
endif
d3d12_deps = [
  spirv_cross_d3d12,
  cc.find_library('version', required: d3d12),
]

d3d12 = d3d12.require(d3d12_header)
foreach h : d3d12_headers_extra
  d3d12 = d3d12.require(h)
endforeach
foreach d : d3d12_deps
  d3d12 = d3d12.require(d.found())
endforeach

components.set('d3d12', d3d12.allowed())
if d3d12.allowed()
  conf_internal.set('PL_HAVE_D3D12_DEBUG',
    cc.has_header_symbol('d3d12sdklayers.h', 'IID_ID3D12InfoQueue'))
  add_project_arguments(['-DCOBJMACROS'], language: ['c', 'cpp'])
  build_deps += declare_dependency(dependencies: d3d12_deps)
  tests += 'd3d12.c'
  sources += [
    'd3d12/context.c',
    'd3d12/formats.c',
    'd3d12/gpu.c',
    'd3d12/gpu_buf.c',
    'd3d12/gpu_tex.c',
    'd3d12/gpu_pass.c',
    'd3d12/swapchain.c',
    'd3d12/utils.c',
  ]
elif d3d12_header
  sources += 'd3d12/stubs.c'
endif
