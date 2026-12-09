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
 * Example: Live reconfiguration of exposure time and gain, including switching
 * between auto gain/exposure ("Continuous") and manual mode ("Off") while the
 * pipeline is PLAYING.
 *
 * Usage:
 *   ./reconfigure_exposure_gain                  # uses Basler CamEmu
 *   ./reconfigure_exposure_gain <serial-number>  # uses a physical camera
 */

#include <gst/gst.h>
#ifdef G_OS_UNIX
#  include <glib-unix.h>
#endif
#include <stdlib.h>

typedef struct {
  GMainLoop* loop;
  GstElement* pylonsrc;
  GObject* cam;
  const gchar* exposure_prop;
  const gchar* gain_prop;
  gint step;
} AppContext;

/* Set an enum property by its GenICam symbolic name (e.g. "Off", "Continuous")
 * without needing compile-time enum constants for dynamically registered types.
 */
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
    g_printerr("Enum value '%s' not found for %s\n", value_name, prop_name);
    return FALSE;
  }

  g_object_set(obj, prop_name, ev->value, NULL);
  return TRUE;
}

/* Set a numeric property (double or int64) clamped to its GParamSpec range. */
static gboolean set_numeric_clamped(GObject* obj, const gchar* prop_name,
                                    gdouble value, gdouble* applied_out) {
  GParamSpec* pspec =
      g_object_class_find_property(G_OBJECT_GET_CLASS(obj), prop_name);
  if (!pspec) {
    return FALSE;
  }

  if (G_IS_PARAM_SPEC_DOUBLE(pspec)) {
    GParamSpecDouble* dspec = G_PARAM_SPEC_DOUBLE(pspec);
    gdouble clamped = CLAMP(value, dspec->minimum, dspec->maximum);
    gdouble actual = 0.0;
    g_object_set(obj, prop_name, clamped, NULL);
    g_object_get(obj, prop_name, &actual, NULL);
    if (applied_out) {
      *applied_out = actual;
    }
    return TRUE;
  }

  if (G_IS_PARAM_SPEC_INT64(pspec)) {
    GParamSpecInt64* ispec = G_PARAM_SPEC_INT64(pspec);
    gint64 clamped = CLAMP((gint64)value, ispec->minimum, ispec->maximum);
    gint64 actual = 0;
    g_object_set(obj, prop_name, clamped, NULL);
    g_object_get(obj, prop_name, &actual, NULL);
    if (applied_out) {
      *applied_out = (gdouble)actual;
    }
    return TRUE;
  }

  return FALSE;
}

static const gchar* pick_first_property(GObject* obj,
                                        const gchar* const* candidates) {
  GObjectClass* klass = G_OBJECT_GET_CLASS(obj);
  for (gsize i = 0; candidates[i] != NULL; ++i) {
    if (g_object_class_find_property(klass, candidates[i]) != NULL) {
      return candidates[i];
    }
  }
  return NULL;
}

#ifdef G_OS_UNIX
static gboolean on_sigint(gpointer user_data) {
  AppContext* ctx = (AppContext*)user_data;
  g_print("Interrupt caught, exiting...\n");
  g_main_loop_quit(ctx->loop);
  return G_SOURCE_REMOVE;
}
#endif

static gboolean on_step_timer(gpointer user_data) {
  AppContext* ctx = (AppContext*)user_data;
  gdouble actual_exp = 0.0;
  gdouble actual_gain = 0.0;

  switch (ctx->step) {
    case 0:
      g_print("[step 0] Enabling Auto Gain & Auto Exposure (if supported)\n");
      set_enum_by_name(ctx->cam, "GainAuto", "Continuous");
      set_enum_by_name(ctx->cam, "ExposureAuto", "Continuous");
      break;

    case 1:
      /* Always turn GainAuto / ExposureAuto "Off" BEFORE writing manual values.
       * On Basler cameras, manual Gain / ExposureTime writes are rejected or
       * overwritten while the corresponding *Auto feature is Continuous/Once.
       */
      g_print("[step 1] Switching Auto -> Manual: low exposure, low gain\n");
      set_enum_by_name(ctx->cam, "GainAuto", "Off");
      set_enum_by_name(ctx->cam, "ExposureAuto", "Off");
      if (ctx->exposure_prop &&
          set_numeric_clamped(ctx->cam, ctx->exposure_prop, 2000.0,
                              &actual_exp)) {
        g_print("  %s = %.1f\n", ctx->exposure_prop, actual_exp);
      }
      if (ctx->gain_prop &&
          set_numeric_clamped(ctx->cam, ctx->gain_prop, 2.0, &actual_gain)) {
        g_print("  %s = %.2f\n", ctx->gain_prop, actual_gain);
      }
      break;

    case 2:
      g_print("[step 2] Manual reconfiguration: higher exposure and gain\n");
      if (ctx->exposure_prop &&
          set_numeric_clamped(ctx->cam, ctx->exposure_prop, 15000.0,
                              &actual_exp)) {
        g_print("  %s = %.1f\n", ctx->exposure_prop, actual_exp);
      }
      if (ctx->gain_prop &&
          set_numeric_clamped(ctx->cam, ctx->gain_prop, 10.0, &actual_gain)) {
        g_print("  %s = %.2f\n", ctx->gain_prop, actual_gain);
      }
      break;

    case 3:
      g_print("[step 3] Restoring Auto Gain & Auto Exposure (if supported)\n");
      set_enum_by_name(ctx->cam, "GainAuto", "Continuous");
      set_enum_by_name(ctx->cam, "ExposureAuto", "Continuous");
      break;

    default:
      g_print("Done.\n");
      g_main_loop_quit(ctx->loop);
      return G_SOURCE_REMOVE;
  }

  ctx->step++;
  return G_SOURCE_CONTINUE;
}

static gboolean on_bus_message(GstBus* bus, GstMessage* msg,
                               gpointer user_data) {
  AppContext* ctx = (AppContext*)user_data;
  (void)bus;

  switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
      GError* err = NULL;
      gchar* dbg = NULL;
      gst_message_parse_error(msg, &err, &dbg);
      g_printerr("ERROR from %s: %s (%s)\n", GST_OBJECT_NAME(msg->src),
                 err->message, dbg ? dbg : "no debug info");
      g_error_free(err);
      g_free(dbg);
      g_main_loop_quit(ctx->loop);
      break;
    }
    case GST_MESSAGE_ELEMENT: {
      const GstStructure* st = gst_message_get_structure(msg);
      if (st && (gst_structure_has_name(st, "pylonsrc-capture-error") ||
                 gst_structure_has_name(st, "pylonsrc-reconnect"))) {
        gchar* s = gst_structure_to_string(st);
        g_print("Bus event: %s\n", s);
        g_free(s);
      }
      break;
    }
    default:
      break;
  }

  return TRUE;
}

int main(int argc, char** argv) {
  static const gchar* const exposure_candidates[] = {
      "ExposureTime", "ExposureTimeAbs", "ExposureTimeRaw", NULL};
  static const gchar* const gain_candidates[] = {"Gain", "GainRaw", NULL};

  AppContext ctx = {0};
  GstElement* pipe = NULL;
  GstBus* bus = NULL;
  guint bus_watch = 0;
  GError* error = NULL;
  gchar* desc = NULL;
  gint ret = EXIT_FAILURE;

  if (argc > 1) {
    desc = g_strdup_printf(
        "pylonsrc name=src device-serial-number=%s capture-error=skip "
        "grab-timeout=2000 ! fakesink",
        argv[1]);
  } else {
    g_setenv("PYLON_CAMEMU", "1", TRUE);
    desc = g_strdup(
        "pylonsrc name=src device-serial-number=0815-0000 "
        "! video/x-raw,format=GRAY8,width=640,height=480 ! fakesink");
  }

  gst_init(&argc, &argv);

  pipe = gst_parse_launch_full(desc, NULL, GST_PARSE_FLAG_FATAL_ERRORS, &error);
  g_free(desc);
  if (!pipe) {
    g_printerr("Failed to parse pipeline: %s\n", error->message);
    g_error_free(error);
    goto out;
  }

  ctx.pylonsrc = gst_bin_get_by_name(GST_BIN(pipe), "src");
  ctx.loop = g_main_loop_new(NULL, FALSE);
#ifdef G_OS_UNIX
  g_unix_signal_add(SIGINT, on_sigint, &ctx);
#endif

  bus = gst_pipeline_get_bus(GST_PIPELINE(pipe));
  bus_watch = gst_bus_add_watch(bus, on_bus_message, &ctx);
  gst_object_unref(bus);

  if (gst_element_set_state(pipe, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    g_printerr("Failed to set pipeline to PLAYING\n");
    goto cleanup;
  }

  /* Obtain the dynamic "cam" child object once the camera is open. */
  ctx.cam =
      gst_child_proxy_get_child_by_name(GST_CHILD_PROXY(ctx.pylonsrc), "cam");
  if (!ctx.cam) {
    g_printerr("Failed to obtain cam child proxy\n");
    goto stop_pipe;
  }

  ctx.exposure_prop = pick_first_property(ctx.cam, exposure_candidates);
  ctx.gain_prop = pick_first_property(ctx.cam, gain_candidates);
  g_print("Detected camera properties: exposure=%s, gain=%s\n",
          ctx.exposure_prop ? ctx.exposure_prop : "(none)",
          ctx.gain_prop ? ctx.gain_prop : "(none)");

  /* Run the reconfiguration sequence while streaming */
  g_timeout_add(500, on_step_timer, &ctx);
  g_main_loop_run(ctx.loop);
  ret = EXIT_SUCCESS;

stop_pipe:
  gst_element_set_state(pipe, GST_STATE_NULL);
cleanup:
  if (ctx.cam) {
    g_object_unref(ctx.cam);
  }
  g_source_remove(bus_watch);
  g_main_loop_unref(ctx.loop);
  gst_object_unref(ctx.pylonsrc);
  gst_object_unref(pipe);
out:
  gst_deinit();
  return ret;
}
