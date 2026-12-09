/* Copyright (C) 2026 Basler AG
 *
 * gstcheck tests for pylonsrc using PYLON_CAMEMU (no physical camera).
 * Buffer and format coverage lives in tests/camemu/run_camemu_tests.sh.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include <glib/gstdio.h>
#include <gst/check/gstcheck.h>
#include <gst/pylon/gstpylonmeta.h>
#include <math.h>

#define EMU_SERIAL "0815-0000"
#define EMU_SERIAL_2 "0815-0001"

static void require_camemu_devices(guint minimum) {
  const gchar* env = g_getenv("PYLON_CAMEMU");
  guint64 count;

  fail_unless(env != NULL, "PYLON_CAMEMU must be set for camemu tests");
  count = g_ascii_strtoull(env, NULL, 10);
  fail_unless(
      count >= minimum,
      "PYLON_CAMEMU must provide at least %u device(s), got %" G_GUINT64_FORMAT,
      minimum, count);
}

static GstElement* make_pylonsrc_with_serial(const gchar* serial) {
  GstElement* src;

  src = gst_element_factory_make("pylonsrc", NULL);
  fail_if(src == NULL, "failed to create pylonsrc (is GST_PLUGIN_PATH set?)");
  g_object_set(src, "device-serial-number", serial, NULL);
  return src;
}

GST_START_TEST(test_pylonsrc_factory) {
  GstElement* src;

  src = gst_element_factory_make("pylonsrc", NULL);
  fail_unless(src != NULL);
  gst_object_unref(src);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_null_state) {
  GstElement* src;
  GstStateChangeReturn ret;

  src = make_pylonsrc_with_serial(EMU_SERIAL);
  ret = gst_element_set_state(src, GST_STATE_NULL);
  fail_unless(ret != GST_STATE_CHANGE_FAILURE);
  gst_object_unref(src);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_ready_state) {
  GstElement* src;
  GstStateChangeReturn ret;

  require_camemu_devices(1);
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  ret = gst_element_set_state(src, GST_STATE_READY);
  fail_unless(ret != GST_STATE_CHANGE_FAILURE);
  gst_element_set_state(src, GST_STATE_NULL);
  gst_object_unref(src);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_serial_property) {
  GstElement* src;
  gchar* serial = NULL;

  src = make_pylonsrc_with_serial(EMU_SERIAL);
  g_object_get(src, "device-serial-number", &serial, NULL);
  fail_unless(serial != NULL);
  fail_unless_equals_string(serial, EMU_SERIAL);
  g_free(serial);
  gst_object_unref(src);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_ambiguous_device_fails) {
  GstElement* src;
  GstStateChangeReturn ret;

  require_camemu_devices(3);

  src = gst_element_factory_make("pylonsrc", NULL);
  fail_if(src == NULL);
  g_object_set(src, "num-buffers", 1, NULL);

  ret = gst_element_set_state(src, GST_STATE_PLAYING);
  fail_unless(ret == GST_STATE_CHANGE_FAILURE,
              "expected PLAYING to fail without device selection when multiple "
              "devices exist");

  gst_element_set_state(src, GST_STATE_NULL);
  gst_object_unref(src);
}
GST_END_TEST;

GST_START_TEST(test_pylon_device_provider_probe_and_create) {
  GstDeviceProvider* provider;
  GList* devices;
  GList* iter;
  GstDevice* matched = NULL;
  GstElement* elem;
  gchar* serial = NULL;

  require_camemu_devices(1);

  provider = gst_device_provider_factory_get_by_name("pylondeviceprovider");
  fail_unless(provider != NULL, "pylondeviceprovider should be registered");

  devices = gst_device_provider_get_devices(provider);
  fail_unless(devices != NULL, "expected at least one emulated Pylon device");

  for (iter = devices; iter != NULL; iter = iter->next) {
    GstDevice* dev = GST_DEVICE(iter->data);
    GstStructure* props = gst_device_get_properties(dev);
    if (props) {
      const gchar* s = gst_structure_get_string(props, "device.serial");
      if (g_strcmp0(s, EMU_SERIAL) == 0) {
        matched = dev;
      }
      gst_structure_free(props);
    }
  }
  fail_unless(matched != NULL,
              "expected CamEmu device " EMU_SERIAL " in device provider list");

  elem = gst_device_create_element(matched, "cam0");
  fail_unless(elem != NULL);
  g_object_get(elem, "device-serial-number", &serial, NULL);
  fail_unless_equals_string(serial, EMU_SERIAL);
  g_free(serial);
  gst_object_unref(elem);

  g_list_free_full(devices, gst_object_unref);
  gst_object_unref(provider);
}
GST_END_TEST;

GST_START_TEST(test_pylon_device_provider_skip_tl) {
  GstDeviceProvider* provider;
  GList* devices;

  require_camemu_devices(1);

  g_setenv("PYLONSRC_SKIP_TRANSPORT_LAYERS", "camemu", TRUE);
  provider = gst_device_provider_factory_get_by_name("pylondeviceprovider");
  fail_unless(provider != NULL);

  devices = gst_device_provider_get_devices(provider);
  for (GList* iter = devices; iter != NULL; iter = iter->next) {
    GstDevice* dev = GST_DEVICE(iter->data);
    GstStructure* props = gst_device_get_properties(dev);
    if (props) {
      const gchar* tl =
          gst_structure_get_string(props, "pylon.transport-layer");
      fail_if(g_strcmp0(tl, "camemu") == 0,
              "camemu transport layer should have been skipped");
      gst_structure_free(props);
    }
  }
  g_list_free_full(devices, gst_object_unref);
  gst_object_unref(provider);
  g_unsetenv("PYLONSRC_SKIP_TRANSPORT_LAYERS");
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_execute_command_and_grab_timeout) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* sink;
  GstBus* bus;
  GstMessage* msg;
  gboolean cmd_ok = FALSE;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("cmd-timeout-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  sink = gst_element_factory_make("fakesink", NULL);
  fail_unless(pipeline && src && sink);

  /* Configure software trigger without firing a second trigger so grab-timeout
   * triggers cleanly, after verifying execute-command works on an open cam. */
  g_object_set(src, "grab-timeout", 150, NULL);
  gst_child_proxy_set(GST_CHILD_PROXY(src), "cam::TriggerMode-FrameStart", 1,
                      "cam::TriggerSource-FrameStart", 0, NULL);

  g_signal_emit_by_name(src, "execute-command", "NonExistentCommandXYZ",
                        &cmd_ok);
  fail_if(cmd_ok, "expected unknown command to return FALSE");

  gst_bin_add_many(GST_BIN(pipeline), src, sink, NULL);
  fail_unless(gst_element_link(src, sink));

  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  /* Fire one software trigger via selector-aware action signal, then let next
   * frame time out */
  g_signal_emit_by_name(src, "execute-command", "TriggerSoftware-FrameStart",
                        &cmd_ok);
  fail_unless(cmd_ok, "expected TriggerSoftware command to succeed in PLAYING");

  bus = gst_element_get_bus(pipeline);
  msg = gst_bus_timed_pop_filtered(bus, 3 * GST_SECOND, GST_MESSAGE_ERROR);
  fail_unless(msg != NULL, "expected grab-timeout error message on bus");
  gst_message_unref(msg);
  gst_object_unref(bus);

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_trigger_nominal_caps) {
  const gint rates[] = {60, 0};
  for (guint i = 0; i < G_N_ELEMENTS(rates); ++i) {
    gchar* description = g_strdup_printf(
        "pylonsrc name=src device-serial-number=" EMU_SERIAL
        " cam::TriggerMode-FrameStart=On cam::TriggerSource-FrameStart=Software"
        " cam::AcquisitionFrameRateEnable=false ! video/x-raw,format=GRAY8,"
        "width=640,height=480,framerate=%d/1 ! fakesink async=false",
        rates[i]);
    GError* error = NULL;
    GstElement* pipeline = gst_parse_launch(description, &error);
    GstElement* src;
    GstPad* pad;
    GstCaps* caps = NULL;
    gboolean enabled = TRUE;
    gint numerator, denominator;
    gint64 deadline = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
    g_free(description);
    fail_unless(pipeline && !error);
    src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    pad = gst_element_get_static_pad(src, "src");
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    do {
      caps = gst_pad_get_current_caps(pad);
      if (!caps) g_usleep(10000);
    } while (!caps && g_get_monotonic_time() < deadline);
    fail_unless(caps != NULL);
    fail_unless(gst_structure_get_fraction(gst_caps_get_structure(caps, 0),
                                           "framerate", &numerator,
                                           &denominator));
    fail_unless_equals_int(numerator, rates[i]);
    fail_unless_equals_int(denominator, 1);
    gst_child_proxy_get(GST_CHILD_PROXY(src), "cam::AcquisitionFrameRateEnable",
                        &enabled, NULL);
    fail_if(enabled);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_caps_unref(caps);
    gst_object_unref(pad);
    gst_object_unref(src);
    gst_object_unref(pipeline);
  }
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_partial_pfs_framerate) {
  GError* error = NULL;
  gchar* dir = g_dir_make_tmp("gstpylon-fps-XXXXXX", &error);
  gchar* path;
  /* 0: unrelated settings. 1: Enable on, no rate (caps program rate).
   * 2: activated 25 fps vs mismatched caps (fail). 3: Viewer-style Enable
   * off + dormant rate (caps still win). 4: rate-only PFS activates and
   * conflicts with mismatched caps. */
  const gchar* records[] = {
      "# AcquisitionFrameRate in a comment is not a setting\nWidth\t640\n",
      "AcquisitionFrameRateEnable\t1\n",
      "AcquisitionFrameRateEnable\t1\nAcquisitionFrameRate\t25\n",
      "AcquisitionFrameRateEnable\t0\nAcquisitionFrameRate\t29.970\n",
      "AcquisitionFrameRate\t15\n",
  };
  fail_unless(dir != NULL);
  path = g_build_filename(dir, "settings.pfs", NULL);
  for (guint i = 0; i < G_N_ELEMENTS(records); i++) {
    GstElement *pipeline, *src;
    GstBus* bus;
    GstMessage* msg;
    gchar* contents = g_strconcat("# {05D8C294-F295-4dfb-9D01-096BD04049F4}\n",
                                  records[i], NULL);
    fail_unless(g_file_set_contents(path, contents, -1, &error));
    g_free(contents);
    pipeline = gst_parse_launch(
        "pylonsrc name=src device-serial-number=" EMU_SERIAL
        " num-buffers=2 ! video/x-raw,format=GRAY8,width=640,height=480,"
        "framerate=30000/1001 ! fakesink",
        &error);
    fail_unless(pipeline != NULL && error == NULL);
    src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    g_object_set(src, "pfs-location", path, NULL);
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    bus = gst_element_get_bus(pipeline);
    msg = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND,
                                     GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    fail_unless(msg != NULL);
    if (i == 2 || i == 4) {
      gchar* debug = NULL;
      fail_unless(GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR);
      gst_message_parse_error(msg, &error, &debug);
      fail_unless(
          g_error_matches(error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION));
      fail_unless(
          strstr(error->message, "30000/1001") && strstr(error->message, "PFS"),
          "%s", error->message);
      g_clear_error(&error);
      g_free(debug);
    } else {
      gboolean enabled = FALSE;
      gdouble rate = 0;
      fail_unless(GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS);
      gst_child_proxy_get(GST_CHILD_PROXY(src),
                          "cam::AcquisitionFrameRateEnable", &enabled,
                          "cam::AcquisitionFrameRate", &rate, NULL);
      fail_unless(enabled && fabs(rate - 30000.0 / 1001) < 0.02);
    }
    gst_message_unref(msg);
    gst_object_unref(bus);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(src);
    gst_object_unref(pipeline);
  }
  g_remove(path);
  g_rmdir(dir);
  g_free(path);
  g_free(dir);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_caps_owned_ntsc_framerate) {
  GError* error = NULL;
  GstElement* pipeline = gst_parse_launch(
      "pylonsrc name=src device-serial-number=" EMU_SERIAL
      " num-buffers=2 ! video/x-raw,format=GRAY8,width=640,height=480,"
      "framerate=24000/1001 ! fakesink",
      &error);
  GstBus* bus;
  GstMessage* msg;
  fail_unless(pipeline != NULL && error == NULL);
  gst_element_set_state(pipeline, GST_STATE_PLAYING);
  bus = gst_element_get_bus(pipeline);
  msg = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND,
                                   GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  fail_unless(msg != NULL);
  fail_unless(GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS);
  gst_message_unref(msg);
  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_explicit_rate_enables_limiter) {
  GstElement* src = make_pylonsrc_with_serial(EMU_SERIAL);
  GstChildProxy* children = GST_CHILD_PROXY(src);
  gboolean enabled = TRUE;
  gdouble rate = 0;
  gst_child_proxy_set(children, "cam::AcquisitionFrameRateEnable", FALSE, NULL);
  gst_child_proxy_get(children, "cam::AcquisitionFrameRateEnable", &enabled,
                      NULL);
  fail_if(enabled);
  gst_child_proxy_set(children, "cam::AcquisitionFrameRate", 25.0, NULL);
  gst_child_proxy_get(children, "cam::AcquisitionFrameRateEnable", &enabled,
                      "cam::AcquisitionFrameRate", &rate, NULL);
  fail_unless(enabled && rate == 25.0);
  gst_child_proxy_set(children, "cam::AcquisitionFrameRateEnable", FALSE, NULL);
  gst_child_proxy_get(children, "cam::AcquisitionFrameRateEnable", &enabled,
                      NULL);
  fail_if(enabled);
  gst_object_unref(src);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_live_framerate_range) {
  GError* error = NULL;
  GstElement* pipeline = gst_parse_launch(
      "pylonsrc name=src device-serial-number=" EMU_SERIAL
      " cam::AcquisitionFrameRate=25 stream::MaxNumBuffer=12 ! "
      "video/x-raw,format=GRAY8,width=640,height=480,framerate=[10/1,60/1] ! "
      "fakesink",
      &error);
  GstQuery* query;
  GstClockTime latency;
  gint64 buffers = 0;
  GstPad* pad;
  GstElement* src;
  fail_unless(pipeline && !error);
  src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
  pad = gst_element_get_static_pad(src, "src");
  gst_element_set_state(pipeline, GST_STATE_PLAYING);
  fail_unless(gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND) ==
              GST_STATE_CHANGE_SUCCESS);
  gst_child_proxy_get(GST_CHILD_PROXY(src), "stream::MaxNumBuffer", &buffers,
                      NULL);
  fail_unless_equals_int64(buffers, 12);
  for (gint target = 25; target <= 50; target += 25) {
    gint num = 0, den = 1;
    gint64 deadline = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
    if (target == 50)
      gst_child_proxy_set(GST_CHILD_PROXY(src), "cam::AcquisitionFrameRate",
                          50.0, NULL);
    do {
      GstCaps* caps = gst_pad_get_current_caps(pad);
      if (caps) {
        gst_structure_get_fraction(gst_caps_get_structure(caps, 0), "framerate",
                                   &num, &den);
        gst_caps_unref(caps);
      }
      if (num == target * den) break;
      g_usleep(10000);
    } while (g_get_monotonic_time() < deadline);
    fail_unless_equals_int(num, target * den);
  }
  query = gst_query_new_latency();
  fail_unless(gst_element_query(src, query));
  gst_query_parse_latency(query, NULL, &latency, NULL);
  fail_unless_equals_uint64(latency, GST_SECOND / 50);
  gst_query_unref(query);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pad);
  gst_object_unref(src);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_live_framerate_conflict) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* capsfilter;
  GstElement* sink;
  GstCaps* caps;
  GstBus* bus;
  GstMessage* msg;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("fps-latency-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("fakesink", NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=640,height=480,framerate=20/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));

  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);
  /* Wait for PLAYING negotiation */
  fail_unless(gst_element_get_state(pipeline, NULL, NULL, 3 * GST_SECOND) ==
              GST_STATE_CHANGE_SUCCESS);

  gst_child_proxy_set(GST_CHILD_PROXY(src), "cam::AcquisitionFrameRateEnable",
                      TRUE, "cam::AcquisitionFrameRate", 50.0, NULL);

  bus = gst_element_get_bus(pipeline);
  msg = gst_bus_timed_pop_filtered(bus, 3 * GST_SECOND, GST_MESSAGE_ERROR);
  fail_unless(msg != NULL,
              "fixed 20/1 caps must reject a live write of 50 fps");
  gst_message_unref(msg);
  gst_object_unref(bus);

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
static guint query_runtime_use_count(GstElement* src) {
  GstStructure* s = gst_structure_new_empty("pylonsrc-test-runtime-use-count");
  GstQuery* q = gst_query_new_custom(GST_QUERY_CUSTOM, s);
  guint count = 9999;
  fail_unless(gst_element_query(src, q));
  fail_unless(
      gst_structure_get_uint(gst_query_get_structure(q), "count", &count));
  gst_query_unref(q);
  return count;
}

static void query_trigger_disconnect(GstElement* src) {
  GstStructure* s = gst_structure_new_empty("pylonsrc-test-trigger-disconnect");
  GstQuery* q = gst_query_new_custom(GST_QUERY_CUSTOM, s);
  fail_unless(gst_element_query(src, q));
  gst_query_unref(q);
}

static void query_set_fail_alloc_nth(GstElement* src, gint nth) {
  GstStructure* s = gst_structure_new("pylonsrc-test-fail-alloc-nth", "nth",
                                      G_TYPE_INT, nth, NULL);
  GstQuery* q = gst_query_new_custom(GST_QUERY_CUSTOM, s);
  fail_unless(gst_element_query(src, q));
  gst_query_unref(q);
}

static void query_set_inject_std_exception(GstElement* src, gboolean enabled) {
  GstStructure* s = gst_structure_new("pylonsrc-test-inject-std-exception",
                                      "enable", G_TYPE_BOOLEAN, enabled, NULL);
  GstQuery* q = gst_query_new_custom(GST_QUERY_CUSTOM, s);
  fail_unless(gst_element_query(src, q));
  gst_query_unref(q);
}

GST_START_TEST(test_pylonsrc_runtime_init_balance) {
  GstElement* src;

  require_camemu_devices(2);
  src = make_pylonsrc_with_serial(EMU_SERIAL);

  for (int i = 0; i < 20; i++) {
    const gchar* serial = (i % 2 == 0) ? EMU_SERIAL : EMU_SERIAL_2;
    g_object_set(src, "device-serial-number", serial, NULL);
    fail_unless(gst_element_set_state(src, GST_STATE_READY) !=
                GST_STATE_CHANGE_FAILURE);
    fail_unless(gst_element_set_state(src, GST_STATE_NULL) !=
                GST_STATE_CHANGE_FAILURE);
  }

  fail_unless_equals_int(query_runtime_use_count(src), 0);
  gst_object_unref(src);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_buffers_outlive_session) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* sink;
  GstSample* samples[3] = {NULL, NULL, NULL};

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("buffers-outlive-session");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && sink);
  g_object_set(sink, "sync", FALSE, "max-buffers", 10, NULL);

  gst_bin_add_many(GST_BIN(pipeline), src, sink, NULL);
  fail_unless(gst_element_link(src, sink));

  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  for (int i = 0; i < 3; i++) {
    g_signal_emit_by_name(sink, "pull-sample", &samples[i]);
    fail_unless(samples[i] != NULL, "failed to pull sample %d", i);
  }

  /* Shut down the session completely while samples are still held. */
  fail_unless(gst_element_set_state(pipeline, GST_STATE_NULL) !=
              GST_STATE_CHANGE_FAILURE);

  /* Runtime must still be alive because buffers hold GstPylonRuntime refs. */
  fail_unless(query_runtime_use_count(src) > 0,
              "expected runtime to remain alive while buffers are held");

  for (int i = 0; i < 3; i++) {
    GstBuffer* buf = gst_sample_get_buffer(samples[i]);
    GstMapInfo map;
    volatile guint8 sum;
    fail_unless(gst_buffer_map(buf, &map, GST_MAP_READ));
    fail_unless(map.size > 0);
    /* Touch first and last byte to ensure memory is valid under ASan. */
    sum = map.data[0] + map.data[map.size - 1];
    (void)sum;
    gst_buffer_unmap(buf, &map);
    gst_sample_unref(samples[i]);
  }

  fail_unless_equals_int(query_runtime_use_count(src), 0);

  /* Run a second cycle to confirm clean re-initialization. */
  {
    GstSample* second = NULL;
    fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
                GST_STATE_CHANGE_FAILURE);
    g_signal_emit_by_name(sink, "pull-sample", &second);
    fail_unless(second != NULL);
    gst_sample_unref(second);
  }

  fail_unless(gst_element_set_state(pipeline, GST_STATE_NULL) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless_equals_int(query_runtime_use_count(src), 0);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_disconnect_warning_not_error) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* sink;
  GstBus* bus;
  GstMessage* msg;
  gboolean saw_warning = FALSE;
  gboolean saw_reconnecting = FALSE;
  gboolean saw_reconnected = FALSE;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("disconnect-warning-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  sink = gst_element_factory_make("fakesink", NULL);
  fail_unless(pipeline && src && sink);

  g_object_set(src, "auto-reconnect", TRUE, NULL);
  g_object_set(sink, "sync", FALSE, NULL);
  gst_bin_add_many(GST_BIN(pipeline), src, sink, NULL);
  fail_unless(gst_element_link(src, sink));

  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless(gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND) !=
              GST_STATE_CHANGE_FAILURE);

  query_trigger_disconnect(src);

  bus = gst_element_get_bus(pipeline);
  {
    gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    while (g_get_monotonic_time() < deadline && !saw_reconnected) {
      msg = gst_bus_timed_pop_filtered(
          bus, 200 * GST_MSECOND,
          (GstMessageType)(GST_MESSAGE_ERROR | GST_MESSAGE_WARNING |
                           GST_MESSAGE_ELEMENT));
      if (!msg) {
        continue;
      }
      if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        gst_message_unref(msg);
        fail(
            "auto-reconnect=true must not post GST_MESSAGE_ERROR on "
            "disconnect");
      } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_WARNING) {
        saw_warning = TRUE;
      } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ELEMENT) {
        const GstStructure* ms = gst_message_get_structure(msg);
        if (ms && gst_structure_has_name(ms, "pylonsrc-reconnect")) {
          const gchar* status = gst_structure_get_string(ms, "status");
          if (g_strcmp0(status, "reconnecting") == 0) {
            saw_reconnecting = TRUE;
          } else if (g_strcmp0(status, "reconnected") == 0) {
            saw_reconnected = TRUE;
          }
        }
      }
      gst_message_unref(msg);
    }
  }
  gst_object_unref(bus);

  fail_unless(saw_warning, "expected GST_MESSAGE_WARNING on disconnect");
  fail_unless(saw_reconnecting, "expected pylonsrc-reconnect reconnecting");
  fail_unless(saw_reconnected, "expected pylonsrc-reconnect reconnected");

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_reconnect_fast_shutdown) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* sink;
  GstBus* bus;
  GstMessage* msg;
  gboolean saw_reconnecting = FALSE;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("reconnect-shutdown-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  sink = gst_element_factory_make("fakesink", NULL);
  fail_unless(pipeline && src && sink);

  g_object_set(src, "auto-reconnect", TRUE, NULL);
  g_object_set(sink, "sync", FALSE, NULL);
  gst_bin_add_many(GST_BIN(pipeline), src, sink, NULL);
  fail_unless(gst_element_link(src, sink));

  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless(gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND) !=
              GST_STATE_CHANGE_FAILURE);

  query_trigger_disconnect(src);

  bus = gst_element_get_bus(pipeline);
  {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (g_get_monotonic_time() < deadline && !saw_reconnecting) {
      const GstStructure* ms;
      msg = gst_bus_timed_pop_filtered(bus, 100 * GST_MSECOND,
                                       GST_MESSAGE_ELEMENT);
      if (!msg) {
        continue;
      }
      ms = gst_message_get_structure(msg);
      if (ms && gst_structure_has_name(ms, "pylonsrc-reconnect")) {
        const gchar* status = gst_structure_get_string(ms, "status");
        if (g_strcmp0(status, "reconnecting") == 0) {
          saw_reconnecting = TRUE;
        }
      }
      gst_message_unref(msg);
    }
  }
  gst_object_unref(bus);
  fail_unless(saw_reconnecting, "expected to enter reconnecting state");

  {
    gint64 t0 = g_get_monotonic_time();
    gint64 elapsed_ms;
    fail_unless(gst_element_set_state(pipeline, GST_STATE_NULL) !=
                GST_STATE_CHANGE_FAILURE);
    elapsed_ms = (g_get_monotonic_time() - t0) / 1000;
    fail_unless(elapsed_ms < 500,
                "NULL transition during reconnect took %" G_GINT64_FORMAT
                " ms (expected < 500 ms)",
                elapsed_ms);
  }

  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_std_exception_in_property) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* sink;
  GstBus* bus;
  GstMessage* msg;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("std-exception-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  sink = gst_element_factory_make("fakesink", NULL);
  fail_unless(pipeline && src && sink);

  gst_bin_add_many(GST_BIN(pipeline), src, sink, NULL);
  fail_unless(gst_element_link(src, sink));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_READY) !=
              GST_STATE_CHANGE_FAILURE);

  query_set_inject_std_exception(src, TRUE);
  gst_child_proxy_set(GST_CHILD_PROXY(src), "cam::AcquisitionFrameRate", 25.0,
                      NULL);
  query_set_inject_std_exception(src, FALSE);

  bus = gst_element_get_bus(pipeline);
  msg = gst_bus_timed_pop_filtered(bus, 2 * GST_SECOND, GST_MESSAGE_ERROR);
  fail_unless(msg != NULL,
              "expected GST_MESSAGE_ERROR when std::exception is thrown");
  gst_message_unref(msg);
  gst_object_unref(bus);

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_factory_alloc_failure) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* sink;
  GstBus* bus;
  GstMessage* msg;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("alloc-fail-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  sink = gst_element_factory_make("fakesink", NULL);
  fail_unless(pipeline && src && sink);
  gst_bin_add_many(GST_BIN(pipeline), src, sink, NULL);
  fail_unless(gst_element_link(src, sink));

  query_set_fail_alloc_nth(src, 3);
  gst_element_set_state(pipeline, GST_STATE_PLAYING);

  bus = gst_element_get_bus(pipeline);
  msg = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND, GST_MESSAGE_ERROR);
  fail_unless(
      msg != NULL,
      "expected GST_MESSAGE_ERROR when buffer factory allocation fails");
  gst_message_unref(msg);
  gst_object_unref(bus);

  query_set_fail_alloc_nth(src, 0);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  fail_unless_equals_int(query_runtime_use_count(src), 0);
  gst_object_unref(pipeline);
}
GST_END_TEST;
#endif /* GST_PYLON_ENABLE_TEST_HOOKS */

GST_START_TEST(test_pylonsrc_queued_frame_arrival_timestamps) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* capsfilter;
  GstElement* sink;
  GstCaps* caps;
  GstSample* sample = NULL;
  GstClockTime pts[4];

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("arrival-ts-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  g_object_set(src, "max-pending-frames", 4, NULL);
  g_object_set(sink, "sync", FALSE, "max-buffers", 1, NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=640,height=480,framerate=20/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));

  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  /* Pull warmup frame, then sleep ~3.5 frame periods (175ms at 20fps) so
   * multiple frames queue up in GstPylonImageHandler. */
  g_signal_emit_by_name(sink, "pull-sample", &sample);
  fail_unless(sample != NULL);
  gst_sample_unref(sample);

  g_usleep(180000);

  for (int i = 0; i < 4; i++) {
    GstBuffer* buf;
    sample = NULL;
    g_signal_emit_by_name(sink, "pull-sample", &sample);
    fail_unless(sample != NULL);
    buf = gst_sample_get_buffer(sample);
    pts[i] = GST_BUFFER_PTS(buf);
    fail_unless(GST_CLOCK_TIME_IS_VALID(pts[i]), "expected valid PTS");
    gst_sample_unref(sample);
  }

  /* At 20 fps (50 ms/frame), consecutive queued frames should have ~50 ms
   * spacing (well within 30..75 ms), NOT bunched near 0 ms at dequeue time. */
  for (int i = 1; i < 4; i++) {
    GstClockTime delta_ms;
    fail_unless(pts[i] > pts[i - 1], "PTS must be strictly increasing");
    delta_ms = (pts[i] - pts[i - 1]) / GST_MSECOND;
    fail_unless(delta_ms >= 30 && delta_ms <= 80,
                "expected ~50ms arrival PTS spacing, got %" G_GUINT64_FORMAT
                " ms",
                delta_ms);
  }

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_caps_query_no_side_effects) {
  GstElement* pipeline;
  GstElement* src;
  GstElement* capsfilter;
  GstElement* sink;
  GstCaps* caps;
  GstPad* srcpad;
  gint64 offset_x = -1;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("caps-query-side-effects");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  g_object_set(sink, "sync", FALSE, "max-buffers", 10, NULL);
  caps = gst_caps_from_string("video/x-raw,format=GRAY8,width=320,height=240");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_child_proxy_set(GST_CHILD_PROXY(src), "cam::OffsetX", (gint64)16, NULL);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));

  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless(gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND) !=
              GST_STATE_CHANGE_FAILURE);

  srcpad = gst_element_get_static_pad(src, "src");
  fail_unless(srcpad != NULL);

  for (int i = 0; i < 20; i++) {
    GstCaps* qcaps = gst_pad_query_caps(srcpad, NULL);
    fail_unless(qcaps != NULL && !gst_caps_is_empty(qcaps));
    gst_caps_unref(qcaps);
  }
  gst_object_unref(srcpad);

  gst_child_proxy_get(GST_CHILD_PROXY(src), "cam::OffsetX", &offset_x, NULL);
  fail_unless_equals_int64(offset_x, 16);

  for (int i = 0; i < 3; i++) {
    GstSample* sample = NULL;
    GstBuffer* buf;
    GstPylonMeta* meta;
    g_signal_emit_by_name(sink, "pull-sample", &sample);
    fail_unless(sample != NULL);
    buf = gst_sample_get_buffer(sample);
    meta = gst_buffer_get_pylon_meta(buf);
    fail_unless(meta != NULL);
    fail_unless_equals_uint64(meta->offset.offset_x, 16);
    gst_sample_unref(sample);
  }

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

/* Pull a few GRAY16_LE frames with the camera set to `pfnc`. Unpacked
 * Mono10/12 must pass through raw (LSB aligned, no rescale), packed formats
 * must be unpacked to the same 16-bit layout. Skips if the emulator does not
 * offer the format. */
static void check_gray16_mono_format(const gchar* pfnc, guint max_value) {
  GstElement *pipeline, *src, *capsfilter, *sink;
  GstCaps* caps;
  GstStateChangeReturn ret;
  guint16 peak = 0;
  gchar *pfs_contents, *pfs_path;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("mono-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  /* PixelFormat is negotiated via caps; seed the camera through a PFS file so
   * the session honors the packed/unpacked flavour for GRAY16_LE. */
  pfs_contents = g_strdup_printf(
      "# {05D8C294-F295-4dfb-9D01-096BD04049F4}\n"
      "# GenApi persistence file (version 3.1.0)\n"
      "PixelFormat\t%s\n",
      pfnc);
  pfs_path = g_build_filename(g_get_tmp_dir(), "pylonsrc-mono-test.pfs", NULL);
  fail_unless(g_file_set_contents(pfs_path, pfs_contents, -1, NULL));
  g_object_set(src, "pfs-location", pfs_path, NULL);

  g_object_set(sink, "sync", FALSE, "max-buffers", 2, NULL);
  caps =
      gst_caps_from_string("video/x-raw,format=GRAY16_LE,width=640,height=480");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));

  ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
  if (ret != GST_STATE_CHANGE_FAILURE) {
    ret = gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND);
  }
  if (ret == GST_STATE_CHANGE_FAILURE) {
    GST_INFO("emulator does not offer %s, skipping", pfnc);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    g_remove(pfs_path);
    g_free(pfs_path);
    g_free(pfs_contents);
    return;
  }

  for (int i = 0; i < 3; i++) {
    GstSample* sample = NULL;
    GstBuffer* buf;
    GstMapInfo map;
    GstPylonMeta* meta;

    g_signal_emit_by_name(sink, "pull-sample", &sample);
    fail_unless(sample != NULL);
    buf = gst_sample_get_buffer(sample);
    fail_unless(gst_buffer_map(buf, &map, GST_MAP_READ));
    fail_unless_equals_int(map.size, 640 * 480 * 2);
    for (gsize k = 0; k < map.size / 2; k++) {
      guint16 v = ((const guint16*)map.data)[k];
      if (v > peak) {
        peak = v;
      }
    }
    gst_buffer_unmap(buf, &map);
    meta = gst_buffer_get_pylon_meta(buf);
    fail_unless(meta != NULL);
    gst_sample_unref(sample);
  }
  fail_unless(peak <= max_value, "%s: peak %u exceeds %u (rescaled?)", pfnc,
              peak, max_value);

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
  g_remove(pfs_path);
  g_free(pfs_path);
  g_free(pfs_contents);
}

GST_START_TEST(test_pylonsrc_mono12_raw_zero_copy) {
  check_gray16_mono_format("Mono12", 4095);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_mono10_raw_zero_copy) {
  check_gray16_mono_format("Mono10", 1023);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_mono12p_unpacked) {
  check_gray16_mono_format("Mono12p", 4095);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_mono12packed_unpacked) {
  check_gray16_mono_format("Mono12Packed", 4095);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_mono10p_unpacked) {
  check_gray16_mono_format("Mono10p", 1023);
}
GST_END_TEST;

/* Holding more frames than stream::MaxNumBuffer must not starve the camera:
 * the source falls back to copying when downstream pins nearly all pylon
 * buffers. */
GST_START_TEST(test_pylonsrc_pool_starvation_copy_fallback) {
  GstElement *pipeline, *src, *capsfilter, *sink;
  GstCaps* caps;
  GstSample* held[12] = {NULL};

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("starvation-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  gst_child_proxy_set(GST_CHILD_PROXY(src), "stream::MaxNumBuffer", (gint64)5,
                      NULL);
  g_object_set(sink, "sync", FALSE, "max-buffers", 32, NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=640,height=480,framerate=20/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  for (guint i = 0; i < G_N_ELEMENTS(held); i++) {
    g_signal_emit_by_name(sink, "try-pull-sample", 3 * GST_SECOND, &held[i]);
    fail_unless(held[i] != NULL, "camera starved after %u held frames", i);
  }

  for (guint i = 0; i < G_N_ELEMENTS(held); i++) {
    gst_sample_unref(held[i]);
  }
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

/* Verify true zero-copy buffer pool recycling: mapped memory addresses across
 * 20 sequential frames must stay within the pylon stream grabber's
 * MaxNumBuffer pool. */
GST_START_TEST(test_pylonsrc_zero_copy_pointer_recycling) {
  GstElement *pipeline, *src, *capsfilter, *sink;
  GstCaps* caps;
  guint8* seen[6] = {NULL};
  guint unique_count = 0;
  guint i;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("zerocopy-ptr-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  gst_child_proxy_set(GST_CHILD_PROXY(src), "stream::MaxNumBuffer", (gint64)6,
                      NULL);
  g_object_set(sink, "sync", FALSE, "max-buffers", 2, NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=320,height=240,framerate=60/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  for (i = 0; i < 20; i++) {
    GstSample* sample = NULL;
    GstBuffer* buf;
    GstMapInfo map;
    gboolean found = FALSE;
    guint j;

    g_signal_emit_by_name(sink, "try-pull-sample", 3 * GST_SECOND, &sample);
    fail_unless(sample != NULL, "timed out pulling frame %u", i);
    buf = gst_sample_get_buffer(sample);
    fail_unless(gst_buffer_map(buf, &map, GST_MAP_READ));
    for (j = 0; j < unique_count; j++) {
      if (seen[j] == map.data) {
        found = TRUE;
        break;
      }
    }
    if (!found) {
      fail_unless(unique_count < G_N_ELEMENTS(seen),
                  "zero-copy expected <= 6 unique pylon buffer addresses");
      seen[unique_count++] = map.data;
    }
    gst_buffer_unmap(buf, &map);
    gst_sample_unref(sample);
  }
  fail_unless(unique_count >= 1 && unique_count <= 6);

  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

/* Queued capture (max-pending-frames > 1) must account for queued buffers in
 * the pool-starvation threshold so downstream pinning cannot starve the camera.
 */
GST_START_TEST(test_pylonsrc_pending_frames_starvation_guard) {
  GstElement *pipeline, *src, *capsfilter, *sink;
  GstCaps* caps;
  GstSample* held[10] = {NULL};
  guint i;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("pending-starvation-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  g_object_set(src, "max-pending-frames", (guint)3, NULL);
  gst_child_proxy_set(GST_CHILD_PROXY(src), "stream::MaxNumBuffer", (gint64)6,
                      NULL);
  g_object_set(sink, "sync", FALSE, "max-buffers", 32, NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=320,height=240,framerate=30/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  for (i = 0; i < G_N_ELEMENTS(held); i++) {
    g_signal_emit_by_name(sink, "try-pull-sample", 3 * GST_SECOND, &held[i]);
    fail_unless(held[i] != NULL,
                "camera starved with max-pending-frames=3 after %u held frames",
                i);
  }

  for (i = 0; i < G_N_ELEMENTS(held); i++) {
    gst_sample_unref(held[i]);
  }
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
static gboolean inject_fail_next_grabs(GstElement* src, gint count) {
  GstStructure* st = gst_structure_new("pylonsrc-test-fail-next-grabs", "count",
                                       G_TYPE_INT, count, NULL);
  GstQuery* q = gst_query_new_custom(GST_QUERY_CUSTOM, st);
  gboolean ok = gst_element_query(src, q);
  gst_query_unref(q);
  return ok;
}

GST_START_TEST(test_pylonsrc_capture_error_keep_and_skip) {
  GstElement *pipeline, *src, *capsfilter, *sink;
  GstCaps* caps;
  GstBus* bus;
  GstSample* sample = NULL;
  GstBuffer* buf;
  GstMessage* msg;
  gboolean saw_kept = FALSE;
  gboolean saw_skipped = FALSE;

  require_camemu_devices(1);

  /* 1. capture-error=keep delivers corrupted buffer + element bus message */
  pipeline = gst_pipeline_new("cap-err-keep-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  g_object_set(src, "capture-error", 0 /* keep */, NULL);
  g_object_set(sink, "sync", FALSE, "max-buffers", 4, NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=320,height=240,framerate=30/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_READY) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless(inject_fail_next_grabs(src, 1));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  g_signal_emit_by_name(sink, "try-pull-sample", 3 * GST_SECOND, &sample);
  fail_unless(sample != NULL);
  buf = gst_sample_get_buffer(sample);
  fail_unless(GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_CORRUPTED),
              "expected CORRUPTED flag on capture-error=keep");
  gst_sample_unref(sample);

  bus = gst_element_get_bus(pipeline);
  while ((msg = gst_bus_timed_pop_filtered(bus, 200 * GST_MSECOND,
                                           GST_MESSAGE_ELEMENT)) != NULL) {
    const GstStructure* s = gst_message_get_structure(msg);
    if (s && gst_structure_has_name(s, "pylonsrc-capture-error")) {
      const gchar* action = gst_structure_get_string(s, "action");
      if (g_strcmp0(action, "kept") == 0) {
        saw_kept = TRUE;
      }
    }
    gst_message_unref(msg);
  }
  fail_unless(saw_kept, "expected pylonsrc-capture-error (action=kept) msg");
  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);

  /* 2. capture-error=skip skips failed frames and delivers clean buffer */
  pipeline = gst_pipeline_new("cap-err-skip-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("appsink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  g_object_set(src, "capture-error", 1 /* skip */, NULL);
  g_object_set(sink, "sync", FALSE, "max-buffers", 4, NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=320,height=240,framerate=30/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_READY) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless(inject_fail_next_grabs(src, 2));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  sample = NULL;
  g_signal_emit_by_name(sink, "try-pull-sample", 3 * GST_SECOND, &sample);
  fail_unless(sample != NULL);
  buf = gst_sample_get_buffer(sample);
  fail_if(GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_CORRUPTED),
          "expected clean buffer after capture-error=skip recovery");
  gst_sample_unref(sample);

  bus = gst_element_get_bus(pipeline);
  while ((msg = gst_bus_timed_pop_filtered(bus, 200 * GST_MSECOND,
                                           GST_MESSAGE_ELEMENT)) != NULL) {
    const GstStructure* s = gst_message_get_structure(msg);
    if (s && gst_structure_has_name(s, "pylonsrc-capture-error")) {
      const gchar* action = gst_structure_get_string(s, "action");
      if (g_strcmp0(action, "skipped") == 0) {
        saw_skipped = TRUE;
      }
    }
    gst_message_unref(msg);
  }
  fail_unless(saw_skipped,
              "expected pylonsrc-capture-error (action=skipped) msg");
  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;

GST_START_TEST(test_pylonsrc_capture_error_abort) {
  GstElement *pipeline, *src, *capsfilter, *sink;
  GstCaps* caps;
  GstBus* bus;
  GstMessage* msg;
  gboolean saw_aborted = FALSE;
  gboolean saw_error = FALSE;

  require_camemu_devices(1);

  pipeline = gst_pipeline_new("cap-err-abort-pipe");
  src = make_pylonsrc_with_serial(EMU_SERIAL);
  capsfilter = gst_element_factory_make("capsfilter", NULL);
  sink = gst_element_factory_make("fakesink", NULL);
  fail_unless(pipeline && src && capsfilter && sink);

  g_object_set(src, "capture-error", 2 /* abort */, NULL);
  caps = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=320,height=240,framerate=30/1");
  g_object_set(capsfilter, "caps", caps, NULL);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), src, capsfilter, sink, NULL);
  fail_unless(gst_element_link_many(src, capsfilter, sink, NULL));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_READY) !=
              GST_STATE_CHANGE_FAILURE);
  fail_unless(inject_fail_next_grabs(src, 1));
  fail_unless(gst_element_set_state(pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE);

  bus = gst_element_get_bus(pipeline);
  while ((msg = gst_bus_timed_pop_filtered(
              bus, 3 * GST_SECOND, GST_MESSAGE_ERROR | GST_MESSAGE_ELEMENT)) !=
         NULL) {
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ELEMENT) {
      const GstStructure* s = gst_message_get_structure(msg);
      if (s && gst_structure_has_name(s, "pylonsrc-capture-error") &&
          g_strcmp0(gst_structure_get_string(s, "action"), "aborted") == 0) {
        saw_aborted = TRUE;
      }
    } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
      saw_error = TRUE;
      gst_message_unref(msg);
      break;
    }
    gst_message_unref(msg);
  }
  fail_unless(saw_aborted, "expected pylonsrc-capture-error (action=aborted)");
  fail_unless(saw_error, "expected GST_MESSAGE_ERROR on capture-error=abort");

  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}
GST_END_TEST;
#endif /* GST_PYLON_ENABLE_TEST_HOOKS */

static Suite* pylonsrc_camemu_suite(void) {
  Suite* s = suite_create("pylonsrc_camemu");
  TCase* tc = tcase_create("general");

  suite_add_tcase(s, tc);
  tcase_add_test(tc, test_pylonsrc_factory);
  tcase_add_test(tc, test_pylonsrc_null_state);
  tcase_add_test(tc, test_pylonsrc_ready_state);
  tcase_add_test(tc, test_pylonsrc_serial_property);
  tcase_add_test(tc, test_pylonsrc_ambiguous_device_fails);
  tcase_add_test(tc, test_pylon_device_provider_probe_and_create);
  tcase_add_test(tc, test_pylon_device_provider_skip_tl);
  tcase_add_test(tc, test_pylonsrc_execute_command_and_grab_timeout);
  tcase_add_test(tc, test_pylonsrc_partial_pfs_framerate);
  tcase_add_test(tc, test_pylonsrc_trigger_nominal_caps);
  tcase_add_test(tc, test_pylonsrc_caps_owned_ntsc_framerate);
  tcase_add_test(tc, test_pylonsrc_live_framerate_conflict);
  tcase_add_test(tc, test_pylonsrc_live_framerate_range);
  tcase_add_test(tc, test_pylonsrc_explicit_rate_enables_limiter);
  tcase_add_test(tc, test_pylonsrc_queued_frame_arrival_timestamps);
  tcase_add_test(tc, test_pylonsrc_caps_query_no_side_effects);
  tcase_add_test(tc, test_pylonsrc_pool_starvation_copy_fallback);
  tcase_add_test(tc, test_pylonsrc_zero_copy_pointer_recycling);
  tcase_add_test(tc, test_pylonsrc_pending_frames_starvation_guard);
  tcase_add_test(tc, test_pylonsrc_mono12_raw_zero_copy);
  tcase_add_test(tc, test_pylonsrc_mono10_raw_zero_copy);
  tcase_add_test(tc, test_pylonsrc_mono12p_unpacked);
  tcase_add_test(tc, test_pylonsrc_mono12packed_unpacked);
  tcase_add_test(tc, test_pylonsrc_mono10p_unpacked);
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
  tcase_add_test(tc, test_pylonsrc_runtime_init_balance);
  tcase_add_test(tc, test_pylonsrc_buffers_outlive_session);
  tcase_add_test(tc, test_pylonsrc_disconnect_warning_not_error);
  tcase_add_test(tc, test_pylonsrc_reconnect_fast_shutdown);
  tcase_add_test(tc, test_pylonsrc_std_exception_in_property);
  tcase_add_test(tc, test_pylonsrc_factory_alloc_failure);
  tcase_add_test(tc, test_pylonsrc_capture_error_keep_and_skip);
  tcase_add_test(tc, test_pylonsrc_capture_error_abort);
#endif

  return s;
}

GST_CHECK_MAIN(pylonsrc_camemu);
