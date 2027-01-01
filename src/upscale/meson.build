# Temporal upscalers: linked into the DLLs whose backend context runs them,
# d3d11.dll and the legacy core's (dxgi.dll links the backend too and has no
# use for them).
fs = import('fs')

upscale_args = []
upscale_inc = []
upscale_link_args = []

if host_machine.cpu_family() == 'x86_64'
  dlss_sdk = get_option('dlss_sdk')
  if dlss_sdk != ''
    # NGX's static library comes per C runtime: release (/MT) or debug (/MTd).
    dlss_lib = dlss_sdk / 'lib' / (get_option('buildtype') == 'debug' ? 'nvsdk_ngx_s_dbg.lib' : 'nvsdk_ngx_s.lib')
    if fs.exists(dlss_lib)
      upscale_args += ['-DDXUP_HAVE_DLSS']
      upscale_inc += include_directories(dlss_sdk / 'include')
      upscale_link_args += [dlss_lib]
    else
      warning('dlss_sdk: ' + dlss_lib + ' not found, DLSS left out')
    endif
  endif
  ffx_sdk = get_option('ffx_sdk')
  if ffx_sdk != ''
    upscale_args += ['-DDXUP_HAVE_FFX']
    upscale_inc += include_directories(ffx_sdk / 'api' / 'include', ffx_sdk / 'upscalers' / 'include')
  endif
  xess_sdk = get_option('xess_sdk')
  if xess_sdk != ''
    upscale_args += ['-DDXUP_HAVE_XESS']
    upscale_inc += include_directories(xess_sdk / 'inc')
  endif
endif

upscale_lib = static_library('dxup_upscale',
  files([
    'upscaler.cpp',
    'upscaler_dlss.cpp',
    'upscaler_fsr.cpp',
    'upscaler_internal.cpp',
    'upscaler_sharpen.cpp',
    'upscaler_xess.cpp',
  ]),
  cpp_args            : upscale_args,
  dependencies        : [util_dep],
  include_directories : upscale_inc + [include_directories('..')],
  pic                 : true,
)

upscale_dep = declare_dependency(
  link_with  : [upscale_lib],
  link_args  : upscale_link_args,
  compile_args : upscale_args,
)

# Frame generation (dxgi.frameGeneration): FidelityFX's frame generation swap
# chain, made where the swap chain is (dxgi.dll, and d3d11.dll, which holds
# the same factory code). Headers only from the SDK, no libraries.
framegen_args = []
framegen_inc = []
if host_machine.cpu_family() == 'x86_64' and get_option('ffx_sdk') != ''
  framegen_args += ['-DDXUP_HAVE_FFX']
  framegen_inc += include_directories(get_option('ffx_sdk') / 'api' / 'include',
                                      get_option('ffx_sdk') / 'upscalers' / 'include',
                                      get_option('ffx_sdk') / 'framegeneration' / 'include')
endif

# DLSS frame generation: NVIDIA Streamline's headers only, too.
if host_machine.cpu_family() == 'x86_64' and get_option('streamline_sdk') != ''
  framegen_args += ['-DDXUP_HAVE_STREAMLINE']
  framegen_inc += include_directories(get_option('streamline_sdk') / 'include')
endif

framegen_lib = static_library('dxup_framegen',
  files(['framegen_dlss.cpp', 'framegen_fsr.cpp']),
  cpp_args            : framegen_args,
  dependencies        : [util_dep],
  include_directories : framegen_inc + [include_directories('..')],
  pic                 : true,
)

framegen_dep = declare_dependency(link_with : [framegen_lib])
