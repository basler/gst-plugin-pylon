/* Copyright (C) 2026 Basler AG
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *     1. Redistributions of source code must retain the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer.
 *     2. Redistributions in binary form must reproduce the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer in the documentation and/or other materials
 *        provided with the distribution.
 *     3. Neither the name of the copyright holder nor the names of
 *        its contributors may be used to endorse or promote products
 *        derived from this software without specific prior written
 *        permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED
 * OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Example: Software-triggered frame acquisition using the `execute-command`
 * action signal on pylonsrc and pulling frames from appsink.
 *
 * Usage:
 *   ./software_trigger                  # uses Basler CamEmu
 *   ./software_trigger <serial-number>  # uses a physical camera
 */

#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <stdlib.h>

static gboolean set_enum_by_name(GObject* obj, const gchar* prop_name,
                                 const gchar* value_name) {
  GParamSpec* pspec =
      g_object_class_find_property(G_OBJECT_GET_CLASS(obj), prop_name);
  GEnumClass* enum_cls = NULL;
  GEnumValue* ev = NULL;

  if (!pspec || !G_IS_PARAM_SPEC_ENUM(pspec)) {
    return FALSE;
  }

  enum_cls = G_PARAM_SPEC_ENUM(pspec)->enum_class;
  ev = g_enum_get_value_by_nick(enum_cls, value_name);
  if (!ev) {
    ev = g_enum_get_value_by_name(enum_cls, value_name);
  }
  if (!ev) {
    return FALSE;
  }

  g_object_set(obj, prop_name, ev->value, NULL);
  return TRUE;
}

int main(int argc, char** argv) {
  GstElement* pipe = NULL;
  GstElement* src = NULL;
  GstElement* sink = NULL;
  GObject* cam = NULL;
  GError* error = NULL;
  gchar* desc = NULL;
  gint ret = EXIT_FAILURE;
  const gchar* trigger_cmd = "TriggerSoftware-FrameStart";

  if (argc > 1) {
    desc = g_strdup_printf(
        "pylonsrc name=src device-serial-number=%s grab-timeout=5000 "
        "! appsink name=sink emit-signals=false sync=false async=false",
        argv[1]);
  } else {
    g_setenv("PYLON_CAMEMU", "1", TRUE);
    desc = g_strdup(
        "pylonsrc name=src device-serial-number=0815-0000 grab-timeout=5000 "
        "! video/x-raw,format=GRAY8,width=640,height=480 "
        "! appsink name=sink emit-signals=false sync=false async=false");
  }

  gst_init(&argc, &argv);

  pipe = gst_parse_launch_full(desc, NULL, GST_PARSE_FLAG_FATAL_ERRORS, &error);
  g_free(desc);
  if (!pipe) {
    g_printerr("Failed to create pipeline: %s\n", error->message);
    g_error_free(error);
    goto out;
  }

  src = gst_bin_get_by_name(GST_BIN(pipe), "src");
  sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");

  /* Accessing the "cam" child opens the camera so we can configure trigger
   * mode before transitioning to PLAYING. */
  cam = gst_child_proxy_get_child_by_name(GST_CHILD_PROXY(src), "cam");
  if (!cam) {
    g_printerr("Failed to access cam child\n");
    goto cleanup;
  }

  {
    gchar* model = NULL;
    gboolean is_emu = FALSE;
    g_object_get(cam, "DeviceModelName", &model, NULL);
    is_emu = (model != NULL && g_strcmp0(model, "Emulation") == 0);
    g_free(model);

    if (is_emu) {
      g_print(
          "Basler CamEmu does not generate frames on software trigger; "
          "pulling free-run\n");
      trigger_cmd = NULL;
    } else if (set_enum_by_name(cam, "TriggerSource-FrameStart", "Software") &&
               set_enum_by_name(cam, "TriggerMode-FrameStart", "On")) {
      trigger_cmd = "TriggerSoftware-FrameStart";
      g_print("Configured FrameStart software trigger\n");
    } else if (set_enum_by_name(cam, "TriggerSource", "Software") &&
               set_enum_by_name(cam, "TriggerMode", "On")) {
      trigger_cmd = "TriggerSoftware";
      g_print("Configured software trigger\n");
    } else {
      g_print("Camera does not expose Software trigger; pulling free-run\n");
      trigger_cmd = NULL;
    }
  }

  if (gst_element_set_state(pipe, GST_STATE_PLAYING) ==
          GST_STATE_CHANGE_FAILURE ||
      gst_element_get_state(pipe, NULL, NULL, 5 * GST_SECOND) ==
          GST_STATE_CHANGE_FAILURE) {
    g_printerr("Failed to start pipeline\n");
    goto cleanup;
  }

  /* Wait for caps negotiation to complete (= StartGrabbing() armed) before
   * issuing the first software trigger. */
  {
    GstPad* srcpad = gst_element_get_static_pad(src, "src");
    for (gint w = 0; w < 200; ++w) {
      GstCaps* cur = gst_pad_get_current_caps(srcpad);
      if (cur) {
        gst_caps_unref(cur);
        break;
      }
      g_usleep(10 * 1000);
    }
    gst_object_unref(srcpad);
  }

  for (gint i = 0; i < 5; ++i) {
    GstSample* sample = NULL;
    GstBuffer* buf = NULL;

    if (trigger_cmd) {
      gboolean ok = FALSE;
      g_signal_emit_by_name(src, "execute-command", trigger_cmd, &ok);
      if (!ok) {
        g_printerr("execute-command(%s) failed on frame %d\n", trigger_cmd, i);
        goto stop_pipe;
      }
    }

    sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 5 * GST_SECOND);
    if (!sample) {
      g_printerr("Timed out waiting for frame %d\n", i);
      goto stop_pipe;
    }

    buf = gst_sample_get_buffer(sample);
    g_print("Frame %d: size=%" G_GSIZE_FORMAT " bytes, pts=%" GST_TIME_FORMAT
            "\n",
            i, gst_buffer_get_size(buf), GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
    gst_sample_unref(sample);
  }

  ret = EXIT_SUCCESS;

stop_pipe:
  gst_element_set_state(pipe, GST_STATE_NULL);
cleanup:
  if (cam) {
    g_object_unref(cam);
  }
  gst_object_unref(sink);
  gst_object_unref(src);
  gst_object_unref(pipe);
out:
  gst_deinit();
  return ret;
}
