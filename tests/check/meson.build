valgrind_dep = dependency('valgrind', required: false).partial_dependency(compile_args : true)
if valgrind_dep.found()
  cdata.set('HAVE_VALGRIND', 1)
endif

# name, condition when to skip the test, extra deps, extra sources, env overrides
pylon_tests = [
  [ 'generic/states' ],
  [ 'generic/meta', false, [gstpylon_dep] ],
  [ 'pylon/pylonsrc_camemu', false, [gstpylon_dep], [], { 'PYLON_CAMEMU': '3', 'CK_DEFAULT_TIMEOUT': '30' } ],
  [ 'pylon/pylonsrc_concurrency', false, [gstpylon_dep], [], { 'PYLON_CAMEMU': '2', 'CK_DEFAULT_TIMEOUT': '60' } ],
]

test_defines = [
  '-UG_DISABLE_ASSERT',
  '-UG_DISABLE_CAST_CHECKS',
  '-DGST_CHECK_TEST_ENVIRONMENT_BEACON="GST_PLUGIN_LOADING_WHITELIST"',
  '-DGST_TEST_FILES_PATH="' + meson.current_source_dir() + '/../files"',
  '-DGST_USE_UNSTABLE_API',
]
if get_option('test-hooks')
  test_defines += ['-DGST_PYLON_ENABLE_TEST_HOOKS']
endif

pluginsdirs = []
if gst_dep.type_name() == 'pkgconfig'
  pbase = dependency('gstreamer-plugins-base-' + api_version, required: true)
  pluginsdirs = [gst_dep.get_variable(pkgconfig : 'pluginsdir'),
                 pbase.get_variable(pkgconfig : 'pluginsdir')]
  gst_plugin_scanner_dir = gst_dep.get_variable(pkgconfig : 'pluginscannerdir', default_value : '')
else
  gst_plugin_scanner_dir = subproject('gstreamer').get_variable('gst_scanner_dir')
endif


## workaround for gstreamer isssue on e.g. Ubuntu 22.04 x86_64 and aarch6
if gst_plugin_scanner_dir != '' and not fs.exists(gst_plugin_scanner_dir)
  if host_machine.cpu_family() == 'x86_64'
    gst_plugin_scanner_dir = '/usr/lib/x86_64-linux-gnu/gstreamer1.0/gstreamer-1.0/'
  elif host_machine.cpu_family() == 'aarch64'
    gst_plugin_scanner_dir = '/usr/lib/aarch64-linux-gnu/gstreamer1.0/gstreamer-1.0/'
  endif
endif
##

gst_plugin_scanner_path = join_paths(gst_plugin_scanner_dir, 'gst-plugin-scanner')

state_ignore_elements = '''
pylonsrc
'''

test_deps = [gst_dep, gstbase_dep, gstcheck_dep, gstvideo_dep,
  gstpbutils_dep, valgrind_dep] + glib_deps

# FIXME: add valgrind suppression common/gst.supp gst-plugins-good.supp
foreach t : pylon_tests
  fname = '@0@.c'.format(t.get(0))
  test_name = t.get(0).underscorify()
  extra_sources = t.get(3, [ ])
  extra_deps = t.get(2, [ ])
  skip_test = t.get(1, false)
  env_overrides = t.get(4, {})
  if not skip_test
    env = pylon_build_env
    env.set('GST_PLUGIN_SYSTEM_PATH_1_0', '')
    env.set('GST_STATE_IGNORE_ELEMENTS', state_ignore_elements)
    env.set('CK_DEFAULT_TIMEOUT', env_overrides.get('CK_DEFAULT_TIMEOUT', '20'))
    env.set('GST_PLUGIN_LOADING_WHITELIST', 'gstreamer', 'gst-plugins-base',
        'gst-plugin-pylon@' + meson.global_build_root())
    env.set('GST_PLUGIN_PATH_1_0', [pylon_plugin_dir, meson.global_build_root()] + pluginsdirs)
    env.set('GSETTINGS_BACKEND', 'memory')
    env.set('PYLON_CAMEMU', env_overrides.get('PYLON_CAMEMU', '1'))
    env.set('PYLONSRC_SKIP_TRANSPORT_LAYERS', 'usb,gige,cxp,cameralink')

    env.set('GST_REGISTRY_1_0', join_paths(meson.current_build_dir(), '@0@.registry'.format(test_name)))
    if fs.is_file(gst_plugin_scanner_path) or fs.is_file(gst_plugin_scanner_path + '.exe')
      env.set('GST_PLUGIN_SCANNER_1_0', gst_plugin_scanner_path)
    endif
    exe = executable(test_name, fname, extra_sources,
      include_directories : [configinc],
      c_args : ['-DHAVE_CONFIG_H=1' ] + test_defines,
      build_rpath : pylon_rpath,
      dependencies : test_deps + extra_deps,
    )
    test(test_name, exe, env: env, timeout: env_overrides.get('timeout', 3 * 60))
  endif
endforeach

# Camera-free unit test for the image handler state machine
imagehandler_test = executable(
  'generic_imagehandler',
  'generic/imagehandler.cpp',
  '../../ext/pylon/gstpylonimagehandler.cpp',
  include_directories: [configinc, include_directories('../../ext/pylon')],
  build_rpath: pylon_rpath,
  dependencies: [gst_dep, pylon_dep, dependency('threads')],
  cpp_args: [
    '-DHAVE_CONFIG_H=1',
    '-DGST_PYLON_IMAGEHANDLER_ENABLE_TEST_HOOKS',
  ],
)
test('generic_imagehandler', imagehandler_test, timeout: 30,
  env: {'PYLON_CAMEMU': '1'})

# NVMM color-kind policy (no DeepStream / Jetson headers required)
nvmmcolor_test = executable(
  'generic_nvmmcolor',
  'generic/nvmmcolor.cpp',
  '../../ext/pylon/gstpylonnvmmcolor.cpp',
  include_directories: [configinc, include_directories('../../ext/pylon')],
  dependencies: [gst_dep, gstvideo_dep],
  cpp_args: ['-DHAVE_CONFIG_H=1'],
)
# These unit tests use GStreamer types without loading any elements.
unit_env = pylon_build_env
unit_env.set('GST_PLUGIN_SYSTEM_PATH_1_0', '')
unit_env.set('GST_PLUGIN_PATH_1_0', '')
unit_env.set('GST_REGISTRY_1_0', meson.current_build_dir() / 'unit.registry')
test('generic_nvmmcolor', nvmmcolor_test, timeout: 30, env: unit_env)

# Pylon-free policy helpers (FixateCaps, CaptureErrorDecision, ScanPfsRateFields)
policy_test = executable(
  'generic_policy',
  'generic/policy.cpp',
  '../../ext/pylon/gstpylonpolicy.cpp',
  include_directories: [
    configinc,
    include_directories('../../gst-libs', '../../ext/pylon'),
  ],
  dependencies: [gst_dep],
  cpp_args: ['-DHAVE_CONFIG_H=1'],
)
test('generic_policy', policy_test, timeout: 30, env: unit_env)

# Declarative Gen2 feature prior unit test (no camera required)
featureprior_test = executable(
  'generic_featureprior',
  'generic/featureprior.cpp',
  include_directories: [configinc, include_directories('../../gst-libs')],
  build_rpath: pylon_rpath,
  dependencies: [gst_dep, gstpylon_internal_dep, pylon_dep],
  cpp_args: ['-DHAVE_CONFIG_H=1'],
)
test('generic_featureprior', featureprior_test, timeout: 30, env: unit_env)

# GenDC container zero-copy payload resolution test (CamEmu)
gendc_test = executable(
  'generic_gendc',
  'generic/gendc.cpp',
  include_directories: [
    configinc,
    include_directories('../../ext/pylon'),
    include_directories('../../gst-libs'),
  ],
  build_rpath: pylon_rpath,
  dependencies: [gst_dep, gstpylon_dep, pylon_dep],
  cpp_args: ['-DHAVE_CONFIG_H=1'],
)
gendc_env = unit_env
gendc_env.set('PYLON_CAMEMU', '1')
gendc_env.set('PYLONSRC_SKIP_TRANSPORT_LAYERS', 'usb,gige,cxp,cameralink')
test('generic_gendc', gendc_test, timeout: 30, env: gendc_env)

# Synthetic GenApi XML nodemap unit test (no camera required)
nodemap_test = executable(
  'generic_nodemap',
  'generic/nodemap.cpp',
  '../../ext/pylon/gstpylonframerate.cpp',
  include_directories: [
    configinc,
    include_directories('../../gst-libs', '../../ext/pylon'),
  ],
  build_rpath: pylon_rpath,
  dependencies: [gst_dep, gstpylon_internal_dep],
  cpp_args: ['-DHAVE_CONFIG_H=1'],
)
test('generic_nodemap', nodemap_test, timeout: 30, env: unit_env)

# Camera-free unit tests for packed mono unpack, padded repack, buffer pool,
# and Compression Beyond status validation
capture_test = executable(
  'generic_capture',
  'generic/capture.cpp',
  '../../ext/pylon/gstpyloncapturehelpers.cpp',
  include_directories: [
    configinc,
    include_directories('../../gst-libs', '../../ext/pylon'),
  ],
  build_rpath: pylon_rpath,
  dependencies: [gst_dep, gstvideo_dep, gstpylon_dep, pylon_dep],
  cpp_args: ['-DHAVE_CONFIG_H=1'],
)
test('generic_capture', capture_test, timeout: 30, env: unit_env)