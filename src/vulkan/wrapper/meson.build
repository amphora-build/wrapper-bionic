wrapper_icd = custom_target(
  'wrapper_icd',
  input: [vk_icd_gen, vk_api_xml],
  output: 'wrapper_icd.@0@.json'.format(host_machine.cpu()),
  command: [
    prog_python,
    '@INPUT0@',
    '--api-version', '1.3',
    '--xml', '@INPUT1@',
    '--lib-path', join_paths(get_option('prefix'), get_option('libdir'), 'libvulkan_wrapper.so'),
    '--out', '@OUTPUT@',
  ],
  build_by_default: true,
  install_dir: with_vulkan_icd_dir,
  install: true,
)

wrapper_entrypoints = custom_target(
  'wrapper_entrypoints',
  input: [vk_entrypoints_gen, vk_api_xml],
  output: ['wrapper_entrypoints.h', 'wrapper_entrypoints.c'],
  command: [
    prog_python,
    '@INPUT0@',
    '--xml', '@INPUT1@',
    '--proto',
    '--weak',
    '--beta', with_vulkan_beta.to_string(),
    '--out-h', '@OUTPUT0@',
    '--out-c', '@OUTPUT1@',
    '--prefix', 'wrapper',
  ],
  depend_files: vk_entrypoints_gen_depend_files,
)

wrapper_trampolines_gen = files('vk_wrapper_trampolines_gen.py')

wrapper_trampolines = custom_target(
  'wrapper_trampolines',
  input: [wrapper_trampolines_gen, vk_api_xml],
  output: ['wrapper_trampolines.c', 'wrapper_trampolines.h'],
  command: [
    prog_python,
    '@INPUT0@',
    '--xml', '@INPUT1@',
    '--out-c', '@OUTPUT0@',
    '--out-h', '@OUTPUT1@',
    '--beta', with_vulkan_beta.to_string(),
  ],
  depend_files: vk_dispatch_trampolines_gen_depend_files,
)

wrapper_features_gen = files('vk_wrapper_features_gen.py')

wrapper_features = custom_target(
  'vk_wrapper_features',
  input: [wrapper_features_gen, vk_api_xml],
  output: ['wrapper_features.c'],
  command: [
    prog_python,
    '@INPUT0@',
    '--xml', '@INPUT1@',
    '--out-c', '@OUTPUT0@',
    '--beta', with_vulkan_beta.to_string(),
  ],
  depend_files: vk_physical_device_features_gen_depend_files,
)

wrapper_c_args = []
wrapper_extra_deps = []
if not with_platform_android
  adrenotools_subproj = subproject('libadrenotools')
  wrapper_extra_deps += declare_dependency(
    include_directories: adrenotools_subproj.get_variable('adrenotools_inc'),
    link_with: adrenotools_subproj.get_variable('adrenotools_lib'),
  )
  wrapper_c_args += '-DHAVE_ADRENOTOOLS=1'
endif

wrapper_astcenc_simd = host_machine.cpu_family() == 'aarch64' ? '-DASTCENC_NEON=1' : '-DASTCENC_NEON=0'

libwrapper_astcenc = static_library(
  'wrapper_astcenc',
  files(
  'astcenc/astcenc_averages_and_directions.cpp',
  'astcenc/astcenc_block_sizes.cpp',
  'astcenc/astcenc_color_quantize.cpp',
  'astcenc/astcenc_color_unquantize.cpp',
  'astcenc/astcenc_compress_symbolic.cpp',
  'astcenc/astcenc_compute_variance.cpp',
  'astcenc/astcenc_decompress_symbolic.cpp',
  'astcenc/astcenc_diagnostic_trace.cpp',
  'astcenc/astcenc_entry.cpp',
  'astcenc/astcenc_find_best_partitioning.cpp',
  'astcenc/astcenc_ideal_endpoints_and_weights.cpp',
  'astcenc/astcenc_image.cpp',
  'astcenc/astcenc_integer_sequence.cpp',
  'astcenc/astcenc_mathlib.cpp',
  'astcenc/astcenc_mathlib_softfloat.cpp',
  'astcenc/astcenc_partition_tables.cpp',
  'astcenc/astcenc_percentile_tables.cpp',
  'astcenc/astcenc_pick_best_endpoint_format.cpp',
  'astcenc/astcenc_quantization.cpp',
  'astcenc/astcenc_symbolic_physical.cpp',
  'astcenc/astcenc_weight_align.cpp',
  'astcenc/astcenc_weight_quant_xfer_tables.cpp',
  ),
  cpp_args: [
    wrapper_astcenc_simd, '-DASTCENC_SVE=0', '-DASTCENC_SSE=0', '-DASTCENC_AVX=0',
    '-DASTCENC_POPCNT=0', '-DASTCENC_F16C=0', '-w',
  ],
  gnu_symbol_visibility: 'hidden',
  pic: true,
  override_options: ['cpp_std=c++17', 'werror=false'],
)

gen_bcn_etc2_lut = executable(
  'gen_bcn_etc2_lut', 'gen_bcn_etc2_lut.c',
  native: true,
  dependencies: [
    dependency('threads', native: true),
    meson.get_compiler('c', native: true).find_library('m', required: false),
  ],
  override_options: ['optimization=3'],
)

bcn_etc2_lut = custom_target(
  'bcn_etc2_lut',
  output: 'wrapper_bcn_etc2_lut.c',
  command: [gen_bcn_etc2_lut, '@OUTPUT@'],
)

wrapper_files = files(
  'wrapper_device.c',
  'wrapper_core13.c',
  'wrapper_spirv_lower.c',
  'wrapper_set_fold.c',
  'wrapper_dynamic_stride.c',
  'wrapper_divisor.c',
  'wrapper_device_memory.c',
  'wrapper_instance.c',
  'graphicsenv_hook.cpp',
  'spirv_patcher.cpp',
  'wrapper_astcenc.cpp',
  'wrapper_bcdec.c',
  'wrapper_bcn_etc2.c',
  'wrapper_bcn_gpu.c',
  'wrapper_bcn_hq.c',
  'wrapper_bcn_cache.c',
  'wrapper_log.c',
  'wrapper_physical_device.c',
)

if with_platform_android
  wrapper_files += files('wrapper_android.c')
endif

wrapper_deps = [
  idep_vulkan_lite_runtime,
  idep_vulkan_util,
  idep_vulkan_wsi,
  dep_android,
] + wrapper_extra_deps

wrapper_sym = files('wrapper.sym')

libvulkan_wrapper = shared_library(
  'vulkan_wrapper',
  [wrapper_entrypoints, wrapper_trampolines, wrapper_features, wrapper_files, bcn_etc2_lut],
  include_directories: [
    inc_include,
    inc_src,
  ],
  c_args: wrapper_c_args,
  dependencies: [wrapper_deps, vulkan_wsi_deps],
  link_with: libwrapper_astcenc,
  link_args: [
    '-Wl,-Bsymbolic',
    '-Wl,--version-script=' + join_paths(meson.current_source_dir(), 'wrapper.sym'),
  ],
  link_depends: wrapper_sym,
  gnu_symbol_visibility: 'hidden',
  install: true,
)
