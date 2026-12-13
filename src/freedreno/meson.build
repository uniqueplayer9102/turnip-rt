# Copyright © 2018 Rob Clark
# SPDX-License-Identifier: MIT

inc_freedreno = include_directories(['.', './registers', './registers/adreno', './common'])
inc_freedreno_rnn = include_directories('rnn')

rnn_src_path = dir_source_root + '/src/freedreno/registers'
rnn_install_path = get_option('datadir') + '/freedreno/registers'
rnn_path = rnn_src_path + ':' + get_option('prefix') + '/' + rnn_install_path

dep_libarchive = dependency('libarchive', allow_fallback: true, required: false, disabler : true)
dep_libxml2 = dependency('libxml-2.0', allow_fallback: true, required: false)
prog_gzip = find_program('gzip', required: false)

install_fd_decode_tools = dep_libxml2.found() and prog_gzip.found() and \
  with_tools.contains('freedreno')

subdir('registers')
subdir('common')
subdir('isa')
subdir('ir2')
subdir('ir3')
subdir('fdl')

if system_has_kms_drm
  subdir('drm')
endif

subdir('perfcntrs')

if system_has_kms_drm
  subdir('computerator')
endif

if system_has_kms_drm and with_perfetto and (with_datasources.contains('freedreno') or with_datasources.contains('auto'))
  subdir('ds')
endif

# Everything that depends on rnn requires (indirectly) libxml2:
if dep_libxml2.found() and with_tools.contains('freedreno')
  subdir('rnn')
  subdir('decode')
  subdir('qrisc')
elif with_tools.contains('freedreno')
  message('libxml2 not found, skipping tools that depend on it')
endif

if with_tools.contains('drm-shim')
  subdir('drm-shim')
endif

if with_freedreno_vk
  subdir('vulkan')
endif

if with_radish_vk
  subdir('radish')
endif

# 77 is a convention used by Meson and other build systems to skip tests.
SKIP_RETURN_CODE = 77

check_xml_includes = run_command(
  prog_python,
  files('tests/check_xml_includes.py'),
  check: false
)
if check_xml_includes.returncode() == SKIP_RETURN_CODE
  message('Skipped checking freedreno XML includes.')
elif check_xml_includes.returncode() != 0
  error('XML include check found errors:\n' + check_xml_includes.stdout())
endif

test('check-xml-includes',
  prog_python,
  args : files('tests/check_xml_includes.py'),
  suite : ['freedreno'],
)

if with_radish_vk
  test('radish-subgroup-compile',
    executable('radish-subgroup-compile-test',
      files('tests/radish_subgroup_compile_test.c'),
      include_directories : [inc_freedreno, inc_include, inc_src],
      link_with : libfreedreno_ir3,
      dependencies : [idep_nir, idep_mesautil],
      build_by_default : false,
    ),
    suite : ['freedreno', 'radish'],
  )
  test('radish-subgroup',
    executable('radish-subgroup-test',
      files('tests/radish_subgroup_test.c'),
      include_directories : [inc_freedreno, inc_include],
      build_by_default : false,
    ),
    suite : ['freedreno', 'radish'],
  )
  test('radish-enablement',
    prog_python,
    args : [files('tests/radish_enablement_test.py'), '--icd', libvulkan_radish.full_path()],
    depends : libvulkan_radish,
    suite : ['freedreno', 'radish'],
  )
  test('radish-compatibility',
    prog_python,
    args : [files('tests/radish_compatibility_test.py'), '--icd', libvulkan_radish.full_path()],
    depends : libvulkan_radish,
    suite : ['freedreno', 'radish'],
  )
  ubo_layout_test = executable('radish-ubo-layout-test',
    files('tests/radish_ubo_layout_test.c', 'radish/rd_nir_ubo.c'),
    include_directories : [inc_freedreno, inc_include, inc_src],
    dependencies : [idep_vtn, idep_nir],
    link_with : libfreedreno_ir3,
    build_by_default : false,
  )
  test('radish-ubo-layout', prog_python,
    args : [files('tests/radish_ubo_layout_test.py'), '--test', ubo_layout_test],
    suite : ['freedreno', 'radish'],
  )
  test('radish-ubo-layout-runner', prog_python,
    args : files('tests/radish_ubo_layout_runner_test.py'),
    suite : ['freedreno', 'radish'],
  )
  test('radish-shader-info',
    executable('radish-shader-info-test',
      files('tests/radish_shader_info_test.c'),
      include_directories : [inc_include, inc_src],
      dependencies : [idep_vtn, idep_nir],
      build_by_default : false,
    ),
    suite : ['freedreno', 'radish'],
  )
  test('radish-imageless-runtime',
    executable('radish-imageless-runtime-test',
      files('tests/radish_imageless_runtime_test.c'),
      include_directories : [inc_include, inc_src],
      dependencies : [idep_vulkan_runtime, idep_vulkan_util, idep_mesautil],
      build_by_default : false,
    ),
    suite : ['freedreno', 'radish'],
  )
  test('radish-imageless-runner',
    prog_python,
    args : files('tests/radish_imageless_runner_test.py'),
    suite : ['freedreno', 'radish'],
  )
  test('radish-imageless-extended-runner',
    prog_python,
    args : files('tests/radish_imageless_extended_runner_test.py'),
    suite : ['freedreno', 'radish'],
  )
  test('radish-map-dispatch',
    executable('radish-map-dispatch-test',
      files('tests/radish_map_dispatch_test.c'),
      include_directories : [inc_include, inc_src],
      dependencies : [idep_vulkan_util],
      build_by_default : false,
    ),
    suite : ['freedreno', 'radish'],
  )
  test('radish-correctness_unit',
    prog_python,
    args : [files('tests/radish_correctness_unit_test.py'), '--include', meson.project_source_root() / 'include'],
    suite : ['freedreno', 'radish'],
  )
  test('radish-indirect-packets',
    prog_python,
    args : [files('tests/radish_indirect_packet_test.py'), '--build', meson.project_build_root()],
    suite : ['freedreno', 'radish'],
  )
  test('radish-polygon-mode',
    prog_python,
    args : [files('tests/radish_polygon_mode_test.py'), '--build', meson.project_build_root()],
    suite : ['freedreno', 'radish'],
  )
  test('radish-package',
    prog_python,
    args : files('tests/radish_package_test.py'),
    suite : ['freedreno', 'radish'],
  )
  test('radish-kernel-info',
    prog_python,
    args : files('tests/radish_kernel_info_test.py'),
    suite : ['freedreno', 'radish'],
  )
  test('radish-validator-properties',
    prog_python,
    args : files('tests/radish_validator_property_test.py'),
    suite : ['freedreno', 'radish'],
  )
  test('radish-storage-format-audit',
    prog_python,
    args : files('tests/radish_storage_format_audit.py'),
    suite : ['freedreno', 'radish'],
  )
  test('radish-sanitizers',
    prog_python,
    args : files('tests/radish_sanitizer_test.py'),
    suite : ['freedreno', 'radish'],
  )
  foreach name : ['fp16_layout', 'gmem_clear', 'gmem_damage', 'multi_draw']
    test('radish-' + name,
      prog_python,
      args : files('tests/radish_' + name + '_test.py'),
      suite : ['freedreno', 'radish'],
    )
  endforeach
  test('radish-subword',
    executable('radish-subword-test',
      files('tests/radish_subword_test.c', 'radish/rd_nir_robust.c'),
      include_directories : [inc_freedreno, inc_include, inc_src],
      dependencies : [idep_nir],
      build_by_default : false,
    ),
    suite : ['freedreno', 'radish'],
  )
  test('radish-vertex-image',
    executable('radish-vertex-image-test',
      files('tests/radish_vertex_image_test.c', 'radish/rd_nir_resources.c'),
      include_directories : [inc_freedreno, inc_include, inc_src],
      dependencies : [idep_nir],
      build_by_default : false,
    ),
    suite : ['freedreno', 'radish'],
  )
endif
