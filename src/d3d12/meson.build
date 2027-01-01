d3d12_backend_src = files([
  'd3d12_amd_sampler.cpp',
  'd3d12_backend_device.cpp',
  'd3d12_backend_upscale.cpp',
  'd3d12_backend_motion.cpp',
  'd3d12_backend_screenshot.cpp',
  'd3d12_backend_scale.cpp',
  'd3d12_command_recorder.cpp',
  'd3d12_initial_copy.cpp',
  'd3d12_submit_queue.cpp',
  'd3d12_pipeline_cache.cpp',
  'd3d12_reflex.cpp',
])

# Every draw runs through these: no stack cookies (they also keep functions
# from being inlined). Their local arrays have fixed sizes and indices the API's
# limits bound; what parses shaders and files keeps the compiler's check.
d3d12_draw_path_src = files([
  'd3d12_backend_context.cpp',
  'd3d12_cs_thread.cpp',
])

# The shaders of the backend's own passes (d3d12_internal.hlsl): compiled
# while building, not at their first use in a game.
if is_windows
  fxc = find_program('fxc', required : true)
  foreach shader : [
      ['mipgen_vs', 'vs_5_0', 'mipgen_vs', '/DVS=1'],
      ['mipgen_1d_ps', 'ps_5_0', 'mipgen_ps', '/DDIM=0'],
      ['mipgen_2d_ps', 'ps_5_0', 'mipgen_ps', '/DDIM=1'],
      ['mipgen_3d_ps', 'ps_5_0', 'mipgen_ps', '/DDIM=2'],
      ['draw_auto_cs', 'cs_5_0', 'draw_auto_cs', '/DDRAW_AUTO=1'],
    ]
    d3d12_draw_path_src += custom_target(shader[0],
      input   : 'd3d12_internal.hlsl',
      output  : shader[0] + '.h',
      command : [fxc, '/nologo', '/O3', shader[3], '/T', shader[1], '/E', shader[2], '/Vn', 'g_' + shader[0], '/Fh', '@OUTPUT@', '@INPUT@'],
    )
  endforeach
endif

d3d12_backend_deps = [util_dep, directx_backend_dep]

if is_windows
  d3d12_backend_deps += [d3d12_dep, dxgi_dep, d3dcompiler_dep]
endif

d3d12_backend_lib = static_library('dxup_d3d12',
  d3d12_backend_src,
  dependencies        : d3d12_backend_deps,
  include_directories : ['.', '..'],
  pic                 : true,
)

d3d12_draw_path_lib = static_library('dxup_d3d12_draw',
  d3d12_draw_path_src,
  dependencies        : d3d12_backend_deps,
  include_directories : ['.', '..'],
  cpp_args            : meson.get_compiler('cpp').get_argument_syntax() == 'msvc' ? ['/GS-'] : [],
  pic                 : true,
)

d3d12_backend_dep = declare_dependency(
  link_with           : [d3d12_backend_lib, d3d12_draw_path_lib],
  include_directories : ['.'],
)
