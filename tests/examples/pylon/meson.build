examples = [
  'pylonsrc',
  'list_properties',
  'reconfigure_exposure_gain',
]

examples_app = [
  'software_trigger',
]

examples_meta = [
 'show_meta'
]

# demonstrate usage of pylonsrc
example_targets = {}
foreach example : examples
  example_targets += {
    example: executable(example, example + '.c',
      dependencies: [gstvideo_dep, gst_dep],
      c_args : gst_plugin_pylon_args,
      include_directories : [configinc],
      install: false)
  }
endforeach

gstapp_dep = dependency('gstreamer-app-1.0', version: gst_req, required: false)
if gstapp_dep.found()
  foreach example_app : examples_app
    example_targets += {
      example_app: executable(example_app, example_app + '.c',
        dependencies: [gstapp_dep, gstvideo_dep, gst_dep],
        c_args : gst_plugin_pylon_args,
        include_directories : [configinc],
        install: false)
    }
  endforeach
endif

# Smoke-test headless C examples against CamEmu in `meson test`
foreach ex_name : ['reconfigure_exposure_gain', 'software_trigger']
  if example_targets.has_key(ex_name)
    ex_env = pylon_build_env
    ex_env.set('PYLON_CAMEMU', '1')
    ex_env.set('PYLONSRC_SKIP_TRANSPORT_LAYERS', 'usb,gige,cxp,cameralink')
    ex_env.set('GST_REGISTRY_1_0', meson.current_build_dir() / '@0@.registry'.format(ex_name))
    test('example_c_' + ex_name, example_targets[ex_name],
      env: ex_env, suite: ['examples'], timeout: 60)
  endif
endforeach

# demonstrate usage of pylonsrc with access to metadata
gstpylon_dep = dependency('gstpylon')

foreach example_meta : examples_meta
  executable(example_meta, example_meta + '.c',
    build_rpath: pylon_rpath,
    dependencies: [gstvideo_dep, gst_dep, gstpylon_dep],
    c_args : gst_plugin_pylon_args,
    include_directories : [configinc],
    install: false)
endforeach
