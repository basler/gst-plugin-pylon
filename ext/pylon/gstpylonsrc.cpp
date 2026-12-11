/* Copyright (C) 2022 Basler AG
 *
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

/**
 * SECTION:element-gstpylonsrc
 *
 * The pylonsrc element captures images from Basler cameras.
 *
 * <refsect2>
 * <title>Example launch line</title>
 * |[
 * gst-launch-1.0 -v pylonsrc ! videoconvert ! autovideosink
 * ]|
 * Capture images from a Basler camera and display them.
 * </refsect2>
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "gst/pylon/gstpylondebug.h"
#include "gst/pylon/gstpylonglibraii.h"
#include "gst/pylon/gstpylonmeta.h"
#include "gst/pylon/gstpylonobject.h"
#include "gstpyloncapturehelpers.h"
#include "gstpyloninspect.h"
#include "gstpylonpolicy.h"
#include "gstpylonruntime.h"
#include "gstpylonsession.h"
#include "gstpylonsrc.h"
#include "gstpylontypes.h"
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
#  include "gstpylonsysmembufferfactory.h"
#endif

#include <gst/pylon/gstpylonincludes.h>
#include <gst/video/video.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <string>
#include <type_traits>

struct PylonSrcImpl {
  std::unique_ptr<GstPylonSession> session;
  DeviceSelector device;
  SessionConfig config;
  DynamicBufferPool repack_pool;

  PylonSrcImpl() noexcept = default;
};

static_assert(std::is_nothrow_default_constructible_v<PylonSrcImpl>,
              "PylonSrcImpl must be nothrow default constructible for "
              "placement-new in gst_pylon_src_init");

struct _GstPylonSrc {
  GstPushSrc base_pylonsrc;
  GMutex session_lock;
  alignas(PylonSrcImpl) unsigned char impl_storage[sizeof(PylonSrcImpl)];
  gint rate_changed;
  GstClockTime duration;
  GstVideoInfo video_info;
  /* Downstream advertised GstVideoMeta support in the allocation query. If it
   * did not, padded frames are repacked to the tight stride. */
  gboolean downstream_video_meta;

  GstPylonCaptureErrorEnum capture_error;
  guint max_pending_frames;
  guint grab_timeout;
  gboolean auto_reconnect;

#ifdef NVMM_ENABLED
  GstPylonNvsurfaceLayoutEnum nvsurface_layout;
  guint gpu_id;
#endif
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
  gint test_fail_next_grabs;
#endif
};

static inline PylonSrcImpl& gst_pylon_src_impl(GstPylonSrc* self) noexcept {
  return *std::launder(reinterpret_cast<PylonSrcImpl*>(self->impl_storage));
}

/* Lock-safe C++ -> GStreamer exception boundary.
 * MUST wrap outside ScopedGMutexLock so session_lock is always released before
 * any GST_ELEMENT_ERROR is posted to the bus. */
template <typename Fallback, typename Fn>
static auto TranslateExceptions(GstPylonSrc* self, const char* action_msg,
                                Fallback fallback,
                                Fn&& fn) noexcept -> decltype(fn()) {
  try {
    return fn();
  } catch (const GenICam::GenericException& e) {
    if (action_msg) {
      GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("%s", action_msg),
                        ("%s", e.GetDescription()));
    } else {
      GST_ERROR_OBJECT(self, "Unexpected Pylon exception: %s",
                       e.GetDescription());
    }
    return fallback;
  } catch (const std::exception& e) {
    if (action_msg) {
      GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("%s", action_msg),
                        ("%s", e.what()));
    } else {
      GST_ERROR_OBJECT(self, "Unexpected std::exception: %s", e.what());
    }
    return fallback;
  } catch (...) {
    if (action_msg) {
      GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("%s", action_msg),
                        ("Unknown C++ exception"));
    } else {
      GST_ERROR_OBJECT(self, "Unexpected unknown C++ exception");
    }
    return fallback;
  }
}

template <typename Fn>
static void TranslateExceptionsVoid(GstPylonSrc* self, const char* action_msg,
                                    Fn&& fn) noexcept {
  TranslateExceptions(self, action_msg, 0, [&]() -> int {
    fn();
    return 0;
  });
}

/* prototypes */

static void gst_pylon_src_set_property(GObject* object, guint property_id,
                                       const GValue* value, GParamSpec* pspec);
static void gst_pylon_src_get_property(GObject* object, guint property_id,
                                       GValue* value, GParamSpec* pspec);
static void gst_pylon_src_finalize(GObject* object);

static GstCaps* gst_pylon_src_get_caps(GstBaseSrc* src, GstCaps* filter);
static gboolean gst_pylon_src_is_bayer(GstStructure* st);
static gboolean gst_pylon_src_negotiate(GstBaseSrc* src);
static GstCaps* gst_pylon_src_fixate(GstBaseSrc* src, GstCaps* caps);
static gboolean gst_pylon_src_set_caps(GstBaseSrc* src, GstCaps* caps);
static gboolean gst_pylon_src_decide_allocation(GstBaseSrc* src,
                                                GstQuery* query);
static gboolean gst_pylon_src_start(GstBaseSrc* src);
static gboolean gst_pylon_src_stop(GstBaseSrc* src);
static gboolean gst_pylon_src_unlock(GstBaseSrc* src);
static gboolean gst_pylon_src_unlock_stop(GstBaseSrc* src);
static gboolean gst_pylon_src_query(GstBaseSrc* src, GstQuery* query);
static void gst_pylon_src_add_metadata(GstPylonSrc* self, GstBuffer* buf,
                                       GstClockTime arrival_clock_time);
static GstFlowReturn gst_pylon_src_create(GstPushSrc* src, GstBuffer** buf);
static gboolean gst_pylon_src_start_locked(GstPylonSrc* self, GError** error);
static gboolean gst_pylon_src_teardown_session(GstPylonSrc* self,
                                               GError** error);
static gboolean gst_pylon_src_create_session(GstPylonSrc* self, GError** error);
static void gst_pylon_src_discard_session(GstPylonSrc* self);
static GObject* gst_pylon_src_ref_child(GstPylonSrc* self, guint property_id);
static guint gst_pylon_src_child_name_to_property_id(const gchar* name);

static gboolean gst_pylon_src_execute_command_action(GstPylonSrc* self,
                                                     const gchar* command_name);
static void gst_pylon_src_on_framerate_changed(gpointer user_data, gdouble fps);
static void gst_pylon_src_child_proxy_init(GstChildProxyInterface* iface);

enum {
  PROP_0,
  PROP_DEVICE_USER_NAME,
  PROP_DEVICE_SERIAL_NUMBER,
  PROP_DEVICE_INDEX,
  PROP_USER_SET,
  PROP_PFS_LOCATION,
  PROP_ENABLE_CORRECTION,
  PROP_CAPTURE_ERROR,
  PROP_MAX_PENDING_FRAMES,
  PROP_GRAB_TIMEOUT,
  PROP_AUTO_RECONNECT,
  PROP_CAM,
  PROP_STREAM,
#ifdef NVMM_ENABLED
  PROP_NVSURFACE_LAYOUT,
  PROP_GPU_ID,
#endif
};

enum { SIGNAL_EXECUTE_COMMAND, LAST_SIGNAL };

static guint gst_pylon_src_signals[LAST_SIGNAL] = {0};

#define PROP_DEVICE_USER_NAME_DEFAULT NULL
#define PROP_DEVICE_SERIAL_NUMBER_DEFAULT NULL
#define PROP_DEVICE_INDEX_DEFAULT -1
#define PROP_DEVICE_INDEX_MIN -1
#define PROP_DEVICE_INDEX_MAX G_MAXINT32
#define PROP_USER_SET_DEFAULT NULL
#define PROP_PFS_LOCATION_DEFAULT NULL
#define PROP_ENABLE_CORRECTION_DEFAULT TRUE
#define PROP_CAPTURE_ERROR_DEFAULT ENUM_ABORT
#define PROP_MAX_PENDING_FRAMES_DEFAULT 1
#define PROP_MAX_PENDING_FRAMES_MIN 1
#define PROP_MAX_PENDING_FRAMES_MAX 256
#define PROP_GRAB_TIMEOUT_DEFAULT 0
#define PROP_GRAB_TIMEOUT_MIN 0
#define PROP_GRAB_TIMEOUT_MAX G_MAXUINT32
#define PROP_AUTO_RECONNECT_DEFAULT FALSE
#ifdef NVMM_ENABLED
#  define PROP_GPU_ID_MIN 0
#  define PROP_GPU_ID_MAX G_MAXUINT32
#endif

/* Enum for cature_error */
#define GST_TYPE_CAPTURE_ERROR_ENUM (gst_pylon_capture_error_enum_get_type())

/* Child proxy interface names */
static const gchar* gst_pylon_src_child_proxy_names[] = {"cam", "stream"};

static GType gst_pylon_capture_error_enum_get_type(void) {
  static gsize gtype = 0;
  static const GEnumValue values[] = {
      {ENUM_KEEP, "keep", "Use partial or corrupt buffers"},
      {ENUM_SKIP, "skip",
       "Skip partial or corrupt buffers. A maximum of 100 buffers can be "
       "skipped before the pipeline aborts."},
      {ENUM_ABORT, "abort", "Stop pipeline in case of any capture error"},
      {0, NULL, NULL}};

  if (g_once_init_enter(&gtype)) {
    GType tmp = g_enum_register_static("GstPylonCaptureErrorEnum", values);
    g_once_init_leave(&gtype, tmp);
  }

  return static_cast<GType>(gtype);
}

#ifdef NVMM_ENABLED
#  define GST_TYPE_NVSURFACE_LAYOUT_ENUM \
    (gst_pylon_nvsurface_layout_enum_get_type())

static GType gst_pylon_nvsurface_layout_enum_get_type(void) {
  static gsize gtype = 0;
  static const GEnumValue values[] = {
      {ENUM_BLOCK_LINEAR, "block-linear", "Specifies block linear layout."},
      {ENUM_PITCH, "pitch", "Specifies pitch layout."},
      {0, NULL, NULL}};

  if (g_once_init_enter(&gtype)) {
    GType tmp = g_enum_register_static("GstPylonNvsurfaceLayoutEnum", values);
    g_once_init_leave(&gtype, tmp);
  }

  return static_cast<GType>(gtype);
}
#endif

/* pad templates */
/* pad templates */
// clang-format off
#ifdef NVMM_ENABLED
// 1. Define NVMM caps with PRIORITY (no leading semicolon, intended to be first)
#  define NVMM_GST_VIDEO_CAPS_PRIORITY \
       GST_VIDEO_CAPS_MAKE_WITH_FEATURES("memory:NVMM", \
                                         " {GRAY8, RGB, BGR, YUY2, UYVY} ") ";"
#else
#  define NVMM_GST_VIDEO_CAPS_PRIORITY
#endif

static GstStaticCaps pylon_reference_timestamp_caps =
    GST_STATIC_CAPS("timestamp/x-pylon");

static GstStaticPadTemplate gst_pylon_src_src_template =
    GST_STATIC_PAD_TEMPLATE(
        "src", GST_PAD_SRC, GST_PAD_ALWAYS,
        GST_STATIC_CAPS(
            /* --- 1. Hardware/NVMM Caps (Highest Priority) --- */
            NVMM_GST_VIDEO_CAPS_PRIORITY

            /* --- 2. Standard Raw Caps (System Memory) --- */
            GST_VIDEO_CAPS_MAKE(" {GRAY8, GRAY16_LE, RGB, BGR, YUY2, UYVY} ")
            ";"

            /* --- 3. Bayer Caps (System Memory) --- */
            "video/x-bayer, "
            "format = (string) { " GST_PYLON_BAYER_FORMATS " }, "
            "width = " GST_VIDEO_SIZE_RANGE ", "
            "height = " GST_VIDEO_SIZE_RANGE ", "
            "framerate = " GST_VIDEO_FPS_RANGE
        )
    );
// clang-format on

/* class initialization */
G_DEFINE_TYPE_WITH_CODE(GstPylonSrc, gst_pylon_src, GST_TYPE_PUSH_SRC,
                        gst_pylon_debug_init();
                        G_IMPLEMENT_INTERFACE(GST_TYPE_CHILD_PROXY,
                                              gst_pylon_src_child_proxy_init));

static void gst_pylon_src_class_init(GstPylonSrcClass* klass) {
  GObjectClass* gobject_class = G_OBJECT_CLASS(klass);
  GstBaseSrcClass* base_src_class = GST_BASE_SRC_CLASS(klass);
  GstPushSrcClass* push_src_class = GST_PUSH_SRC_CLASS(klass);
  gchar* cam_params = NULL;
  gchar* cam_blurb = NULL;
  gchar* stream_params = NULL;
  gchar* stream_blurb = NULL;
  const gchar* cam_prolog = NULL;
  const gchar* stream_prolog = NULL;

  /* Setting up pads and setting metadata should be moved to
     base_class_init if you intend to subclass this class. */
  gst_element_class_add_static_pad_template(GST_ELEMENT_CLASS(klass),
                                            &gst_pylon_src_src_template);

  gst_element_class_set_static_metadata(
      GST_ELEMENT_CLASS(klass), "Basler/Pylon source element",
      "Source/Video/Hardware", "Source element for Basler cameras",
      "Basler AG <support.europe@baslerweb.com>");

  gobject_class->set_property = gst_pylon_src_set_property;
  gobject_class->get_property = gst_pylon_src_get_property;
  gobject_class->finalize = gst_pylon_src_finalize;

  g_object_class_install_property(
      gobject_class, PROP_DEVICE_USER_NAME,
      g_param_spec_string(
          "device-user-name", "Device user defined name",
          "The user-defined name of the device to use. May be combined"
          "with other device selection properties to reduce the search.",
          PROP_DEVICE_USER_NAME_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));
  g_object_class_install_property(
      gobject_class, PROP_DEVICE_SERIAL_NUMBER,
      g_param_spec_string(
          "device-serial-number", "Device serial number",
          "The serial number of the device to use. May be combined with "
          "other device selection properties to reduce the search.",
          PROP_DEVICE_SERIAL_NUMBER_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));
  g_object_class_install_property(
      gobject_class, PROP_DEVICE_INDEX,
      g_param_spec_int(
          "device-index", "Device index",
          "The index of the device to use.This index applies to the "
          "resulting device list after applying the other device selection "
          "properties. The index is mandatory if multiple devices match "
          "the given search criteria.",
          PROP_DEVICE_INDEX_MIN, PROP_DEVICE_INDEX_MAX,
          PROP_DEVICE_INDEX_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));
  g_object_class_install_property(
      gobject_class, PROP_USER_SET,
      g_param_spec_string(
          "user-set", "Device user configuration set",
          "The user-defined configuration set to use. Leaving this property "
          "unset, or using 'Auto' result in selecting the "
          "power-on default camera configuration.",
          PROP_USER_SET_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));
  g_object_class_install_property(
      gobject_class, PROP_PFS_LOCATION,
      g_param_spec_string(
          "pfs-location", "PFS file location",
          "The filepath to the PFS file from which to load the device "
          "configuration. "
          "Setting this property will override the user set property if also "
          "set.",
          PROP_PFS_LOCATION_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));

  g_object_class_install_property(
      gobject_class, PROP_ENABLE_CORRECTION,
      g_param_spec_boolean(
          "enable-correction", "Enable correction",
          "If enabled, the values from other parameters will be automatically "
          "corrected. "
          " If any of the properties holds an incorrect value given an "
          "specific configuration "
          "it will be corrected",
          PROP_ENABLE_CORRECTION_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));

  g_object_class_install_property(
      gobject_class, PROP_CAPTURE_ERROR,
      g_param_spec_enum(
          "capture-error", "Capture error strategy",
          "The strategy to use in case of a camera capture error.",
          GST_TYPE_CAPTURE_ERROR_ENUM, PROP_CAPTURE_ERROR_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_CONTROLLABLE)));

  g_object_class_install_property(
      gobject_class, PROP_MAX_PENDING_FRAMES,
      g_param_spec_uint(
          "max-pending-frames", "Maximum pending frames",
          "The maximum number of grabbed frames kept until the streaming "
          "thread takes them. With 1, a new frame replaces a frame that was "
          "not taken yet. With a larger value, frames are queued in order and "
          "the oldest one is dropped when the queue is full, so short "
          "streaming stalls do not lose frames. Queued frames hold pylon grab "
          "buffers, so keep this value well below stream::MaxNumBuffer. "
          "2 is the recommended value for a queue.",
          PROP_MAX_PENDING_FRAMES_MIN, PROP_MAX_PENDING_FRAMES_MAX,
          PROP_MAX_PENDING_FRAMES_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));

  g_object_class_install_property(
      gobject_class, PROP_GRAB_TIMEOUT,
      g_param_spec_uint(
          "grab-timeout", "Grab timeout (ms)",
          "Maximum time in milliseconds to wait for a camera frame before "
          "signalling a read timeout error (0 = wait indefinitely, useful for "
          "sparse hardware triggers).",
          PROP_GRAB_TIMEOUT_MIN, PROP_GRAB_TIMEOUT_MAX,
          PROP_GRAB_TIMEOUT_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_CONTROLLABLE)));

  g_object_class_install_property(
      gobject_class, PROP_AUTO_RECONNECT,
      g_param_spec_boolean(
          "auto-reconnect", "Automatic camera reconnect",
          "Automatically attempt to re-open, restore configuration, and resume "
          "grabbing if the camera connection is lost during streaming.",
          PROP_AUTO_RECONNECT_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_CONTROLLABLE)));

  /**
   * GstPylonSrc::execute-command:
   * @pylonsrc: the #GstPylonSrc instance
   * @command_name: GenICam command name (e.g. "TriggerSoftware",
   *   "TimestampLatch", or "CommandName-SelectorEntry")
   *
   * Action signal to execute a GenICam ICommand feature on the open camera.
   *
   * Returns: %TRUE if the command executed without error, %FALSE otherwise.
   */
  gst_pylon_src_signals[SIGNAL_EXECUTE_COMMAND] = g_signal_new_class_handler(
      "execute-command", G_TYPE_FROM_CLASS(klass),
      static_cast<GSignalFlags>(G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION),
      G_CALLBACK(gst_pylon_src_execute_command_action), NULL, NULL, NULL,
      G_TYPE_BOOLEAN, 1, G_TYPE_STRING);
#ifdef NVMM_ENABLED
  g_object_class_install_property(
      gobject_class, PROP_NVSURFACE_LAYOUT,
      g_param_spec_enum(
          "nvsurface-layout", "Surface layout",
          "Surface layout. May be block-linear or pitch-linear. "
          "For a dGPU, only pitch-linear is valid. Applied when "
          "the device is created.",
          GST_TYPE_NVSURFACE_LAYOUT_ENUM, PROP_NVSURFACE_LAYOUT_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));

  g_object_class_install_property(
      gobject_class, PROP_GPU_ID,
      g_param_spec_uint(
          "gpu-id", "GPU ID",
          "Holds the GPU ID. Valid only for a multi-GPU system.",
          PROP_GPU_ID_MIN, PROP_GPU_ID_MAX, PROP_GPU_ID_DEFAULT,
          static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                   GST_PARAM_MUTABLE_READY)));
#endif

  cam_params = gst_pylon_inspect_camera_properties();
  stream_params = gst_pylon_inspect_stream_properties();

  if (NULL == cam_params || cam_params[0] == '\0') {
    cam_prolog = "No valid cameras where found connected to the system.";
    stream_prolog = cam_prolog;
    g_free(cam_params);
    g_free(stream_params);
    cam_params = g_strdup("");
    stream_params = g_strdup("");
  } else {
    cam_prolog = "The following list details the properties for each camera.\n";
    stream_prolog =
        "The following list details the properties for each stream grabber.\n";
  }

  cam_blurb = g_strdup_printf(
      "The camera to use.\n"
      "\t\t\tAccording to the selected camera "
      "different properties will be available.\n "
      "\t\t\tThese properties can be accessed using the "
      "\"cam::<property>\" syntax.\n"
      "\t\t\t%s%s",
      cam_prolog, cam_params);

  g_object_class_install_property(
      gobject_class, PROP_CAM,
      g_param_spec_object(
          "cam", "Camera", cam_blurb, G_TYPE_OBJECT,
          static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_NAME |
                                   G_PARAM_STATIC_NICK)));

  stream_blurb = g_strdup_printf(
      "The stream grabber to use.\n"
      "\t\t\tAccording to the selected stream grabber "
      "different properties will be available.\n "
      "\t\t\tThese properties can be accessed using the "
      "\"stream::<property>\" syntax.\n"
      "\t\t\t%s%s",
      stream_prolog, stream_params);

  g_object_class_install_property(
      gobject_class, PROP_STREAM,
      g_param_spec_object(
          "stream", "Stream Grabber", stream_blurb, G_TYPE_OBJECT,
          static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_NAME |
                                   G_PARAM_STATIC_NICK)));

  g_free(cam_blurb);
  g_free(stream_blurb);
  g_free(cam_params);
  g_free(stream_params);

  base_src_class->get_caps = GST_DEBUG_FUNCPTR(gst_pylon_src_get_caps);
  base_src_class->negotiate = GST_DEBUG_FUNCPTR(gst_pylon_src_negotiate);
  base_src_class->fixate = GST_DEBUG_FUNCPTR(gst_pylon_src_fixate);
  base_src_class->set_caps = GST_DEBUG_FUNCPTR(gst_pylon_src_set_caps);
  base_src_class->decide_allocation =
      GST_DEBUG_FUNCPTR(gst_pylon_src_decide_allocation);
  base_src_class->start = GST_DEBUG_FUNCPTR(gst_pylon_src_start);
  base_src_class->stop = GST_DEBUG_FUNCPTR(gst_pylon_src_stop);
  base_src_class->unlock = GST_DEBUG_FUNCPTR(gst_pylon_src_unlock);
  base_src_class->unlock_stop = GST_DEBUG_FUNCPTR(gst_pylon_src_unlock_stop);
  base_src_class->query = GST_DEBUG_FUNCPTR(gst_pylon_src_query);
  push_src_class->create = GST_DEBUG_FUNCPTR(gst_pylon_src_create);
}

static void gst_pylon_src_init(GstPylonSrc* self) {
  GstBaseSrc* base = GST_BASE_SRC(self);

  g_mutex_init(&self->session_lock);
  auto* impl = new (self->impl_storage) PylonSrcImpl();
  impl->device.index = PROP_DEVICE_INDEX_DEFAULT;
  impl->config.enable_correction = PROP_ENABLE_CORRECTION_DEFAULT != FALSE;
  self->duration = GST_CLOCK_TIME_NONE;
  self->capture_error = PROP_CAPTURE_ERROR_DEFAULT;
  self->max_pending_frames = PROP_MAX_PENDING_FRAMES_DEFAULT;
  self->grab_timeout = PROP_GRAB_TIMEOUT_DEFAULT;
  self->auto_reconnect = PROP_AUTO_RECONNECT_DEFAULT;
  gst_video_info_init(&self->video_info);
#ifdef NVMM_ENABLED
  self->nvsurface_layout = PROP_NVSURFACE_LAYOUT_DEFAULT;
  self->gpu_id = PROP_GPU_ID_DEFAULT;
#endif

  gst_base_src_set_live(base, TRUE);
  gst_base_src_set_format(base, GST_FORMAT_TIME);
}

static void gst_pylon_src_set_property(GObject* object, guint property_id,
                                       const GValue* value, GParamSpec* pspec) {
  GstPylonSrc* self = GST_PYLON_SRC(object);

  GST_LOG_OBJECT(self, "set_property");

  TranslateExceptionsVoid(self, nullptr, [&]() {
    gboolean enable_correction = FALSE;
    guint grab_timeout = 0;
    gboolean auto_reconnect = FALSE;
#ifdef NVMM_ENABLED
    GstPylonNvsurfaceLayoutEnum nvsurface_layout =
        PROP_NVSURFACE_LAYOUT_DEFAULT;
    guint gpu_id = PROP_GPU_ID_DEFAULT;
#endif

    {
      ScopedGstObjectLock obj_lock(self);
      auto& impl = gst_pylon_src_impl(self);

      switch (property_id) {
        case PROP_DEVICE_USER_NAME: {
          const gchar* s = g_value_get_string(value);
          impl.device.user_name = s ? s : "";
          break;
        }
        case PROP_DEVICE_SERIAL_NUMBER: {
          const gchar* s = g_value_get_string(value);
          impl.device.serial_number = s ? s : "";
          break;
        }
        case PROP_DEVICE_INDEX:
          impl.device.index = g_value_get_int(value);
          break;
        case PROP_USER_SET: {
          const gchar* s = g_value_get_string(value);
          impl.config.user_set = s ? s : "";
          break;
        }
        case PROP_PFS_LOCATION: {
          const gchar* s = g_value_get_string(value);
          impl.config.pfs_location = s ? s : "";
          break;
        }
        case PROP_ENABLE_CORRECTION:
          enable_correction = g_value_get_boolean(value);
          impl.config.enable_correction = enable_correction != FALSE;
          break;
        case PROP_CAPTURE_ERROR:
          self->capture_error =
              static_cast<GstPylonCaptureErrorEnum>(g_value_get_enum(value));
          break;
        case PROP_MAX_PENDING_FRAMES:
          self->max_pending_frames = g_value_get_uint(value);
          break;
        case PROP_GRAB_TIMEOUT:
          self->grab_timeout = g_value_get_uint(value);
          grab_timeout = self->grab_timeout;
          break;
        case PROP_AUTO_RECONNECT:
          self->auto_reconnect = g_value_get_boolean(value);
          auto_reconnect = self->auto_reconnect;
          break;
#ifdef NVMM_ENABLED
        case PROP_NVSURFACE_LAYOUT:
          self->nvsurface_layout =
              static_cast<GstPylonNvsurfaceLayoutEnum>(g_value_get_enum(value));
          nvsurface_layout = self->nvsurface_layout;
          break;
        case PROP_GPU_ID:
          self->gpu_id = g_value_get_uint(value);
          gpu_id = self->gpu_id;
          break;
#endif
        default:
          G_OBJECT_WARN_INVALID_PROPERTY_ID(object, property_id, pspec);
          break;
      }
    }

    /* Propagate live session settings under session_lock (never nested inside
     * GST_OBJECT_LOCK to preserve lock ordering). */
    if (property_id == PROP_ENABLE_CORRECTION ||
        property_id == PROP_GRAB_TIMEOUT || property_id == PROP_AUTO_RECONNECT
#ifdef NVMM_ENABLED
        || property_id == PROP_NVSURFACE_LAYOUT || property_id == PROP_GPU_ID
#endif
    ) {
      ScopedGMutexLock lock(self->session_lock);
      auto& impl = gst_pylon_src_impl(self);
      if (impl.session) {
        switch (property_id) {
          case PROP_ENABLE_CORRECTION:
            impl.session->SetEnableCorrection(enable_correction);
            break;
          case PROP_GRAB_TIMEOUT:
            impl.session->SetGrabTimeout(grab_timeout);
            break;
          case PROP_AUTO_RECONNECT:
            impl.session->SetAutoReconnect(auto_reconnect);
            break;
#ifdef NVMM_ENABLED
          case PROP_NVSURFACE_LAYOUT:
            impl.session->SetNvsurfaceLayout(nvsurface_layout);
            break;
          case PROP_GPU_ID:
            impl.session->SetGpuId(gpu_id);
            break;
#endif
          default:
            break;
        }
      }
    }
  });
}

static void gst_pylon_src_get_property(GObject* object, guint property_id,
                                       GValue* value, GParamSpec* pspec) {
  GstPylonSrc* self = GST_PYLON_SRC(object);

  GST_LOG_OBJECT(self, "get_property");

  TranslateExceptionsVoid(self, nullptr, [&]() {
    if (property_id == PROP_CAM || property_id == PROP_STREAM) {
      GObject* child = nullptr;
      {
        ScopedGMutexLock lock(self->session_lock);
        child = gst_pylon_src_ref_child(self, property_id);
      }
      if (child) {
        g_value_take_object(value, child);
      }
      return;
    }

    ScopedGstObjectLock obj_lock(self);
    auto& impl = gst_pylon_src_impl(self);

    switch (property_id) {
      case PROP_DEVICE_USER_NAME:
        g_value_set_string(value, impl.device.user_name.empty()
                                      ? nullptr
                                      : impl.device.user_name.c_str());
        break;
      case PROP_DEVICE_SERIAL_NUMBER:
        g_value_set_string(value, impl.device.serial_number.empty()
                                      ? nullptr
                                      : impl.device.serial_number.c_str());
        break;
      case PROP_DEVICE_INDEX:
        g_value_set_int(value, impl.device.index);
        break;
      case PROP_USER_SET:
        g_value_set_string(value, impl.config.user_set.empty()
                                      ? nullptr
                                      : impl.config.user_set.c_str());
        break;
      case PROP_PFS_LOCATION:
        g_value_set_string(value, impl.config.pfs_location.empty()
                                      ? nullptr
                                      : impl.config.pfs_location.c_str());
        break;
      case PROP_ENABLE_CORRECTION:
        g_value_set_boolean(value,
                            impl.config.enable_correction ? TRUE : FALSE);
        break;
      case PROP_CAPTURE_ERROR:
        g_value_set_enum(value, self->capture_error);
        break;
      case PROP_MAX_PENDING_FRAMES:
        g_value_set_uint(value, self->max_pending_frames);
        break;
      case PROP_GRAB_TIMEOUT:
        g_value_set_uint(value, self->grab_timeout);
        break;
      case PROP_AUTO_RECONNECT:
        g_value_set_boolean(value, self->auto_reconnect);
        break;
#ifdef NVMM_ENABLED
      case PROP_NVSURFACE_LAYOUT:
        g_value_set_enum(value, self->nvsurface_layout);
        break;
      case PROP_GPU_ID:
        g_value_set_uint(value, self->gpu_id);
        break;
#endif
      default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, property_id, pspec);
        break;
    }
  });
}

static void gst_pylon_src_finalize(GObject* object) {
  GstPylonSrc* self = GST_PYLON_SRC(object);

  GST_LOG_OBJECT(self, "finalize");

  /* Clean up any session opened early via GstChildProxy in NULL state if the
   * element was unreffed without ever transitioning READY -> NULL (stop). */
  {
    ScopedGMutexLock lock(self->session_lock);
    auto& impl = gst_pylon_src_impl(self);
    impl.repack_pool.Reset();
    if (impl.session) {
      gst_pylon_src_discard_session(self);
    }
    impl.~PylonSrcImpl();
  }
  g_mutex_clear(&self->session_lock);

  G_OBJECT_CLASS(gst_pylon_src_parent_class)->finalize(object);
}

/* get caps from subclass */
static GstCaps* gst_pylon_src_get_caps(GstBaseSrc* src, GstCaps* filter) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  return TranslateExceptions(
      self, "Failed to get caps.", static_cast<GstCaps*>(nullptr),
      [&]() -> GstCaps* {
        UniqueGstCaps outcaps;
        UniqueGError error;

        {
          ScopedGMutexLock lock(self->session_lock);
          auto& impl = gst_pylon_src_impl(self);
          if (!impl.session) {
            outcaps.reset(
                gst_pad_get_pad_template_caps(GST_BASE_SRC_PAD(self)));
            GST_INFO_OBJECT(self,
                            "Camera not open yet, returning src template caps "
                            "%" GST_PTR_FORMAT,
                            (gpointer)outcaps.get());
            return outcaps.release();
          }

          GError* raw_err = nullptr;
          outcaps.reset(impl.session->QueryConfiguration(&raw_err));
          error.reset(raw_err);
        }

        if (!outcaps) {
          GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to get caps."),
                            ("%s", error ? error->message : "Unknown error"));
          return nullptr;
        }

        GST_DEBUG_OBJECT(self, "Camera returned caps %" GST_PTR_FORMAT,
                         (gpointer)outcaps.get());

        if (filter) {
          GST_DEBUG_OBJECT(self, "Filtering with %" GST_PTR_FORMAT,
                           (gpointer)filter);
          outcaps.reset(gst_caps_intersect(outcaps.get(), filter));
        }

        GST_INFO_OBJECT(self, "Returning caps %" GST_PTR_FORMAT,
                        (gpointer)outcaps.get());
        return outcaps.release();
      });
}

static gboolean gst_pylon_src_is_bayer(GstStructure* st) {
  gboolean is_bayer = FALSE;

  g_return_val_if_fail(st, FALSE);

  if (0 == g_strcmp0(gst_structure_get_name(st), "video/x-bayer")) {
    is_bayer = TRUE;
  }
  return is_bayer;
}

/* called if, in negotiation, caps need fixating */
static GstCaps* gst_pylon_src_fixate(GstBaseSrc* src, GstCaps* caps) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  return TranslateExceptions(self, nullptr, caps, [&]() -> GstCaps* {
    GstPylonFixatePrefs prefs;

    /* get the configured width/height after applying userset and pfs */
    {
      ScopedGMutexLock lock(self->session_lock);
      auto& impl = gst_pylon_src_impl(self);
      if (impl.session) {
        impl.session->GetStartupGeometry(&prefs.preferred_width,
                                         &prefs.preferred_height);
        impl.session->GetPreferredCapsValues(&prefs.preferred_gst_format,
                                             &prefs.configured_fps);
      }
    }

    GST_DEBUG_OBJECT(self, "Fixating caps %" GST_PTR_FORMAT, (gpointer)caps);

    if (gst_caps_is_fixed(caps)) {
      GST_DEBUG_OBJECT(self, "Caps are already fixed");
      return caps;
    }

    GstCaps* outcaps = FixateCaps(caps, prefs);

    GST_INFO_OBJECT(self, "Fixated caps to %" GST_PTR_FORMAT,
                    (gpointer)outcaps);

    return outcaps;
  });
}

// GstBaseSrc can reuse unchanged fixed caps during renegotiation. Reapply
// them when a child write changed the hardware since the last set_caps.
static gboolean gst_pylon_src_negotiate(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  return TranslateExceptions(
      self, "Failed to negotiate caps.", FALSE, [&]() -> gboolean {
        if (!GST_BASE_SRC_CLASS(gst_pylon_src_parent_class)->negotiate(src))
          return FALSE;
        if (!g_atomic_int_get(&self->rate_changed)) return TRUE;

        // Under an active frame trigger, caps are nominal. A limiter write must
        // not stop/restart grabbing and drop a pulse.
        gboolean triggered = FALSE;
        {
          ScopedGMutexLock lock(self->session_lock);
          auto& impl = gst_pylon_src_impl(self);
          triggered = impl.session && impl.session->HasActiveTrigger();
        }
        if (triggered) {
          g_atomic_int_set(&self->rate_changed, FALSE);
          return TRUE;
        }

        UniqueGstCaps caps(gst_pad_get_current_caps(GST_BASE_SRC_PAD(src)));
        if (!caps) return FALSE;
        return gst_pylon_src_set_caps(src, caps.get());
      });
}

static gboolean gst_pylon_src_set_caps(GstBaseSrc* src, GstCaps* caps) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  static const gint byte_alignment = 4;

  return TranslateExceptions(
      self, "Failed to configure camera.", FALSE, [&]() -> gboolean {
        std::string error_msg;
        const gchar* action = "configure";
        gboolean rate_conflict = FALSE;
        bool post_latency = false;

        {
          ScopedGMutexLock lock(self->session_lock);
          auto& impl = gst_pylon_src_impl(self);
          if (!impl.session) {
            error_msg = "Camera instance not initialised";
          } else {
            auto stop_after_error = [&]() noexcept {
              try {
                GError* stop_error = nullptr;
                impl.session->Stop(&stop_error);
                g_clear_error(&stop_error);
              } catch (...) {
              }
            };

            try {
              GST_INFO_OBJECT(self, "Setting new caps: %" GST_PTR_FORMAT,
                              (gpointer)caps);

              GstStructure* st = gst_caps_get_structure(caps, 0);
              gint width = 0;
              gst_structure_get_int(st, "width", &width);

              if (gst_pylon_src_is_bayer(st) && 0 != width % byte_alignment) {
                error_msg =
                    "Bayer formats require the width to be word aligned "
                    "(4 bytes).";
              } else {
                gint numerator = 0;
                gint denominator = 0;
                gst_structure_get_fraction(st, "framerate", &numerator,
                                           &denominator);

                g_atomic_int_set(&self->rate_changed, FALSE);
                guint max_pending_frames = PROP_MAX_PENDING_FRAMES_DEFAULT;
                {
                  ScopedGstObjectLock obj_lock(self);
                  max_pending_frames = self->max_pending_frames;
                }

                UniqueGError error;
                auto capture_gerror = [&](const gchar* failed_action,
                                          GError* raw_err) {
                  action = failed_action;
                  error.reset(raw_err);
                  rate_conflict = g_error_matches(error.get(), GST_CORE_ERROR,
                                                  GST_CORE_ERROR_NEGOTIATION);
                  error_msg = error ? error->message : "Unknown error";
                  stop_after_error();
                };

                GError* raw_err = nullptr;
                if (!impl.session->Stop(&raw_err) && raw_err) {
                  capture_gerror("stop", raw_err);
                } else if (!impl.session->SetConfiguration(caps, &raw_err) &&
                           raw_err) {
                  capture_gerror("configure", raw_err);
                } else {
                  impl.session->SetMaxPendingFrames(max_pending_frames);
                  if (!impl.session->Start(&raw_err) && raw_err) {
                    capture_gerror("start", raw_err);
                  } else {
                    {
                      ScopedGstObjectLock obj_lock(self);
                      if (numerator != 0) {
                        self->duration = gst_util_uint64_scale(
                            GST_SECOND, denominator, numerator);
                      } else {
                        self->duration = GST_CLOCK_TIME_NONE;
                      }
                    }
                    post_latency = true;

                    if (gst_pylon_src_is_bayer(st)) {
                      gint height = 0;
                      gst_video_info_init(&self->video_info);
                      gst_structure_get_int(st, "height", &height);
                      self->video_info.width = width;
                      self->video_info.height = height;
                    } else if (!gst_video_info_from_caps(&self->video_info,
                                                         caps)) {
                      action = "parse";
                      error_msg =
                          "Failed to parse GstVideoInfo from negotiated caps";
                      post_latency = false;
                      stop_after_error();
                    }
                  }
                }
              }
            } catch (const GenICam::GenericException& e) {
              action = "configure";
              error_msg = e.GetDescription();
              post_latency = false;
              stop_after_error();
            } catch (const std::exception& e) {
              action = "configure";
              error_msg = e.what();
              post_latency = false;
              stop_after_error();
            } catch (...) {
              action = "configure";
              error_msg = "Unknown C++ exception";
              post_latency = false;
              stop_after_error();
            }
          }
        }

        if (post_latency) {
          gst_element_post_message(
              GST_ELEMENT_CAST(self),
              gst_message_new_latency(GST_OBJECT_CAST(self)));
        }

        if (error_msg.empty()) {
          return TRUE;
        }

        if (rate_conflict) {
          GST_ELEMENT_WARNING(
              self, CORE, NEGOTIATION, ("%s", error_msg.c_str()),
              ("Free-running capture requires framerate caps to "
               "agree with an explicitly activated camera rate "
               "limiter. Triggered capture treats caps as nominal."));
          GST_ELEMENT_ERROR(self, CORE, NEGOTIATION, ("%s", error_msg.c_str()),
                            (NULL));
        } else {
          GST_ELEMENT_ERROR(self, LIBRARY, FAILED,
                            ("Failed to %s camera.", action),
                            ("%s", error_msg.c_str()));
        }
        return FALSE;
      });
}

/* setup allocation query */
static gboolean gst_pylon_src_decide_allocation(GstBaseSrc* src,
                                                GstQuery* query) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  self->downstream_video_meta =
      query &&
      gst_query_find_allocation_meta(query, GST_VIDEO_META_API_TYPE, NULL);
  GST_LOG_OBJECT(self, "decide_allocation (downstream video meta: %s)",
                 self->downstream_video_meta ? "yes" : "no");

  return TRUE;
}

static gboolean gst_pylon_src_teardown_session(GstPylonSrc* self,
                                               GError** error) {
  g_return_val_if_fail(self, FALSE);
  g_return_val_if_fail(error && *error == NULL, FALSE);

  auto& impl = gst_pylon_src_impl(self);
  if (!impl.session) {
    return TRUE;
  }

  const gboolean stopped = impl.session->Stop(error);
  impl.session.reset();

  return stopped && *error == NULL;
}

static gboolean gst_pylon_src_create_session(GstPylonSrc* self,
                                             GError** error) {
  g_return_val_if_fail(self, FALSE);
  g_return_val_if_fail(error && *error == NULL, FALSE);

  auto& impl = gst_pylon_src_impl(self);
  DeviceSelector device;
  SessionConfig config;
  guint grab_timeout = PROP_GRAB_TIMEOUT_DEFAULT;
  gboolean auto_reconnect = PROP_AUTO_RECONNECT_DEFAULT;
#ifdef NVMM_ENABLED
  GstPylonNvsurfaceLayoutEnum nvsurface_layout = PROP_NVSURFACE_LAYOUT_DEFAULT;
  guint gpu_id = PROP_GPU_ID_DEFAULT;
#endif

  {
    ScopedGstObjectLock obj_lock(self);
    device = impl.device;
    config = impl.config;
    grab_timeout = self->grab_timeout;
    auto_reconnect = self->auto_reconnect;
#ifdef NVMM_ENABLED
    nvsurface_layout = self->nvsurface_layout;
    gpu_id = self->gpu_id;
#endif
  }

  std::unique_ptr<GstPylonSession> new_session;
  try {
    GST_INFO_OBJECT(
        self,
        "Attempting to create camera device with the following configuration:"
        "\n\tname: %s\n\tserial number: %s\n\tindex: %d\n\tuser set: %s "
        "\n\tPFS "
        "filepath: %s \n\tEnable correction: %s.\n"
        "If defined, the PFS file will override the user set configuration.",
        device.user_name.empty() ? "(null)" : device.user_name.c_str(),
        device.serial_number.empty() ? "(null)" : device.serial_number.c_str(),
        device.index,
        config.user_set.empty() ? "(null)" : config.user_set.c_str(),
        config.pfs_location.empty() ? "(null)" : config.pfs_location.c_str(),
        config.enable_correction ? "True" : "False");

    new_session =
        GstPylonSession::Create(GST_ELEMENT_CAST(self), device, config, error);
    if (new_session) {
      new_session->SetGrabTimeout(grab_timeout);
      new_session->SetAutoReconnect(auto_reconnect);
      UniqueGObject<GObject> cam_obj(new_session->RefCamera());
      if (cam_obj) {
        gst_pylon_object_set_framerate_callback(
            cam_obj.get(), gst_pylon_src_on_framerate_changed, self);
      }
#ifdef NVMM_ENABLED
      new_session->SetNvsurfaceLayout(nvsurface_layout);
      new_session->SetGpuId(gpu_id);
#endif
    }
  } catch (const GenICam::GenericException& e) {
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    return FALSE;
  } catch (const std::exception& e) {
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.what());
    return FALSE;
  } catch (...) {
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Unknown C++ exception");
    return FALSE;
  }

  if (*error) {
    return FALSE;
  }

  impl.session = std::move(new_session);
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
  if (self->test_fail_next_grabs > 0) {
    impl.session->TestFailNextGrabs(self->test_fail_next_grabs);
    self->test_fail_next_grabs = 0;
  }
#endif

  return TRUE;
}

static void gst_pylon_src_discard_session(GstPylonSrc* self) {
  auto& impl = gst_pylon_src_impl(self);
  if (!impl.session) {
    return;
  }

  try {
    GError* cleanup_error = NULL;
    if (!impl.session->Stop(&cleanup_error) && cleanup_error) {
      GST_WARNING_OBJECT(self, "Ignoring stop error during cleanup: %s",
                         cleanup_error->message);
      g_error_free(cleanup_error);
    }
  } catch (const GenICam::GenericException& e) {
    GST_WARNING_OBJECT(self, "Ignoring exception during cleanup stop: %s",
                       e.GetDescription());
  } catch (const std::exception& e) {
    GST_WARNING_OBJECT(self, "Ignoring exception during cleanup stop: %s",
                       e.what());
  } catch (...) {
    GST_WARNING_OBJECT(self, "Ignoring unknown exception during cleanup stop");
  }

  try {
    impl.session.reset();
  } catch (const GenICam::GenericException& e) {
    GST_WARNING_OBJECT(self, "Ignoring exception during cleanup free: %s",
                       e.GetDescription());
  } catch (const std::exception& e) {
    GST_WARNING_OBJECT(self, "Ignoring exception during cleanup free: %s",
                       e.what());
  } catch (...) {
    GST_WARNING_OBJECT(self, "Ignoring unknown exception during cleanup free");
  }
}

static GObject* gst_pylon_src_ref_child(GstPylonSrc* self, guint property_id) {
  g_return_val_if_fail(self, NULL);

  auto& impl = gst_pylon_src_impl(self);
  if (!impl.session) {
    return NULL;
  }

  switch (property_id) {
    case PROP_CAM:
      return impl.session->RefCamera();
    case PROP_STREAM:
      return impl.session->RefStreamGrabber();
    default:
      return NULL;
  }
}

static guint gst_pylon_src_child_name_to_property_id(const gchar* name) {
  if (!g_strcmp0(name, "cam")) {
    return PROP_CAM;
  }

  if (!g_strcmp0(name, "stream")) {
    return PROP_STREAM;
  }

  return PROP_0;
}

/* Caller must hold self->session_lock. Never posts GST_ELEMENT_ERROR while
 * holding session_lock; callers report *error after unlocking. */
static gboolean gst_pylon_src_start_locked(GstPylonSrc* self, GError** error) {
  g_return_val_if_fail(self, FALSE);
  g_return_val_if_fail(error && *error == NULL, FALSE);

  auto& impl = gst_pylon_src_impl(self);
  DeviceSelector device;
  SessionConfig config;
  {
    ScopedGstObjectLock obj_lock(self);
    device = impl.device;
    config = impl.config;
  }

  const gboolean same_device =
      impl.session && impl.session->MatchesRequestedDevice(device);

  if (same_device) {
    GST_INFO_OBJECT(
        self, "Reusing open device; ensuring user-set/PFS/enable-correction");
    const gboolean ret = impl.session->EnsureConfigured(config, error);
    if (!ret || *error) {
      gst_pylon_src_discard_session(self);
      return FALSE;
    }
    return TRUE;
  }

  try {
    if (impl.session) {
      if (!gst_pylon_src_teardown_session(self, error)) {
        gst_pylon_src_discard_session(self);
        return FALSE;
      }
    }

    if (!gst_pylon_src_create_session(self, error)) {
      gst_pylon_src_discard_session(self);
      return FALSE;
    }

    {
      ScopedGstObjectLock obj_lock(self);
      self->duration = GST_CLOCK_TIME_NONE;
    }
    return TRUE;
  } catch (const GenICam::GenericException& e) {
    gst_pylon_src_discard_session(self);
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    return FALSE;
  } catch (const std::exception& e) {
    gst_pylon_src_discard_session(self);
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.what());
    return FALSE;
  } catch (...) {
    gst_pylon_src_discard_session(self);
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Unknown C++ exception");
    return FALSE;
  }
}

/* start and stop processing, ideal for opening/closing the resource */
static gboolean gst_pylon_src_start(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  return TranslateExceptions(
      self, "Failed to start camera.", FALSE, [&]() -> gboolean {
        UniqueGError error;
        gboolean ret = FALSE;
        {
          ScopedGMutexLock lock(self->session_lock);
          GError* raw_err = nullptr;
          ret = gst_pylon_src_start_locked(self, &raw_err);
          error.reset(raw_err);
        }
        if (!ret) {
          GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to start camera."),
                            ("%s", error ? error->message : "Unknown error"));
        }
        return ret;
      });
}

static gboolean gst_pylon_src_stop(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  return TranslateExceptions(
      self, "Failed to stop camera.", FALSE, [&]() -> gboolean {
        UniqueGError error;
        std::string exc_msg;
        gboolean ret = TRUE;

        {
          ScopedGMutexLock lock(self->session_lock);
          auto& impl = gst_pylon_src_impl(self);
          impl.repack_pool.Reset();
          try {
            GST_INFO_OBJECT(self, "Stopping camera device");
            GError* raw_err = nullptr;
            ret = gst_pylon_src_teardown_session(self, &raw_err);
            error.reset(raw_err);
          } catch (const GenICam::GenericException& e) {
            exc_msg = e.GetDescription();
            gst_pylon_src_discard_session(self);
            ret = FALSE;
          } catch (const std::exception& e) {
            exc_msg = e.what();
            gst_pylon_src_discard_session(self);
            ret = FALSE;
          } catch (...) {
            exc_msg = "Unknown C++ exception";
            gst_pylon_src_discard_session(self);
            ret = FALSE;
          }
        }

        if (!exc_msg.empty()) {
          GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to stop camera."),
                            ("%s", exc_msg.c_str()));
        } else if (!ret && error) {
          GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to close camera."),
                            ("%s", error->message));
        }

        return ret;
      });
}

/* unlock any pending access to the resource. subclasses should unlock
 * any function ASAP. */
static gboolean gst_pylon_src_unlock(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  GST_LOG_OBJECT(self, "unlock");

  return TranslateExceptions(self, nullptr, TRUE, [&]() -> gboolean {
    ScopedGMutexLock lock(self->session_lock);
    auto& impl = gst_pylon_src_impl(self);
    if (impl.session) {
      impl.session->InterruptCapture();
    }
    return TRUE;
  });
}

static gboolean gst_pylon_src_unlock_stop(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  GST_LOG_OBJECT(self, "unlock_stop");

  return TranslateExceptions(self, nullptr, TRUE, [&]() -> gboolean {
    ScopedGMutexLock lock(self->session_lock);
    auto& impl = gst_pylon_src_impl(self);
    if (impl.session) {
      impl.session->ClearCaptureInterrupt();
    }
    return TRUE;
  });
}

/* notify subclasses of a query */
static gboolean gst_pylon_src_query(GstBaseSrc* src, GstQuery* query) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  return TranslateExceptions(self, nullptr, FALSE, [&]() -> gboolean {
    gboolean res = FALSE;

    switch (GST_QUERY_TYPE(query)) {
      case GST_QUERY_LATENCY: {
        GstClockTime min_latency;
        GstClockTime max_latency;
        GstClockTime duration;

        {
          ScopedGstObjectLock obj_lock(self);
          duration = self->duration;
        }

        if (GST_CLOCK_TIME_NONE == duration) {
          GST_WARNING_OBJECT(
              src, "Can't report latency since framerate is not fixated yet");
          min_latency = 0;
          max_latency = GST_CLOCK_TIME_NONE;
        } else {
          max_latency = min_latency = duration;
        }

        GST_DEBUG_OBJECT(
            self,
            "report latency min %" GST_TIME_FORMAT " max %" GST_TIME_FORMAT,
            GST_TIME_ARGS(min_latency), GST_TIME_ARGS(max_latency));

        gst_query_set_latency(query, TRUE, min_latency, max_latency);

        res = TRUE;
        break;
      }
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
      case GST_QUERY_CUSTOM: {
        GstStructure* st = gst_query_writable_structure(query);
        if (st &&
            gst_structure_has_name(st, "pylonsrc-test-runtime-use-count")) {
          gst_structure_set(
              st, "count", G_TYPE_UINT,
              static_cast<guint>(GstPylonRuntime::UseCountForTest()), NULL);
          res = TRUE;
        } else if (st && gst_structure_has_name(
                             st, "pylonsrc-test-trigger-disconnect")) {
          ScopedGMutexLock lock(self->session_lock);
          auto& impl = gst_pylon_src_impl(self);
          if (impl.session) {
            impl.session->TestTriggerDisconnect();
            res = TRUE;
          }
        } else if (st &&
                   gst_structure_has_name(st, "pylonsrc-test-fail-alloc-nth")) {
          gint nth = 0;
          gst_structure_get_int(st, "nth", &nth);
          GstPylonSysMemBufferFactory::TestSetFailOnAlloc(nth);
          res = TRUE;
        } else if (st && gst_structure_has_name(
                             st, "pylonsrc-test-inject-std-exception")) {
          gboolean enable = FALSE;
          gst_structure_get_boolean(st, "enable", &enable);
          gst_pylon_object_test_set_inject_std_exception(enable);
          res = TRUE;
        } else if (st && gst_structure_has_name(
                             st, "pylonsrc-test-fail-next-grabs")) {
          gint count = 0;
          gst_structure_get_int(st, "count", &count);
          {
            ScopedGMutexLock lock(self->session_lock);
            auto& impl = gst_pylon_src_impl(self);
            if (impl.session) {
              impl.session->TestFailNextGrabs(count);
              self->test_fail_next_grabs = 0;
            } else {
              self->test_fail_next_grabs = count;
            }
          }
          res = TRUE;
        } else {
          res =
              GST_BASE_SRC_CLASS(gst_pylon_src_parent_class)->query(src, query);
        }
        break;
      }
#endif
      default:
        res = GST_BASE_SRC_CLASS(gst_pylon_src_parent_class)->query(src, query);
        break;
    }

    return res;
  });
}

/* add time metadata to buffer */
static void gst_pylon_src_add_metadata(GstPylonSrc* self, GstBuffer* buf,
                                       GstClockTime arrival_clock_time) {
  GstClock* clock = NULL;
  GstClockTime abs_time = arrival_clock_time;
  GstClockTime base_time = GST_CLOCK_TIME_NONE;
  GstClockTime timestamp = GST_CLOCK_TIME_NONE;
  guint64 offset = G_GUINT64_CONSTANT(0);
  GstVideoFormat format = GST_VIDEO_FORMAT_UNKNOWN;
  GstPylonMeta* pylon_meta = NULL;
  guint width = 0;
  guint height = 0;
  guint n_planes = 0;
  gint stride[GST_VIDEO_MAX_PLANES] = {0};

  g_return_if_fail(self);
  g_return_if_fail(buf);

  pylon_meta = reinterpret_cast<GstPylonMeta*>(
      gst_buffer_get_meta(buf, GST_PYLON_META_API_TYPE));

  {
    ScopedGstObjectLock obj_lock(self);
    /* set duration */
    GST_BUFFER_DURATION(buf) = self->duration;

    base_time = GST_ELEMENT(self)->base_time;
    if (!GST_CLOCK_TIME_IS_VALID(abs_time) &&
        (clock = GST_ELEMENT_CLOCK(self))) {
      gst_object_ref(clock);
    }
  }

  /* Sample at delivery if no clock was available at arrival. Frames from
   * before the running-time origin belong at the start of that timeline. */
  if (clock) {
    abs_time = gst_clock_get_time(clock);
    gst_object_unref(clock);
  }
  if (GST_CLOCK_TIME_IS_VALID(abs_time) && GST_CLOCK_TIME_IS_VALID(base_time)) {
    timestamp = abs_time >= base_time ? abs_time - base_time : 0;
  }
  offset = pylon_meta->block_id != GST_BUFFER_OFFSET_NONE
               ? pylon_meta->block_id
               : pylon_meta->image_number;

  GST_BUFFER_PTS(buf) = timestamp;
  GST_BUFFER_OFFSET(buf) = offset;
  GST_BUFFER_OFFSET_END(buf) = offset + 1;

  /* add pylon timestamp as reference timestamp meta */
  UniqueGstCaps ref(gst_static_caps_get(&pylon_reference_timestamp_caps));
  gst_buffer_add_reference_timestamp_meta(buf, ref.get(), pylon_meta->timestamp,
                                          GST_CLOCK_TIME_NONE);

  /* add video meta data (raw video formats only; Bayer has format UNKNOWN) */
  format = GST_VIDEO_INFO_FORMAT(&self->video_info);
  width = GST_VIDEO_INFO_WIDTH(&self->video_info);
  height = GST_VIDEO_INFO_HEIGHT(&self->video_info);
  n_planes = GST_VIDEO_INFO_N_PLANES(&self->video_info);

  if (format != GST_VIDEO_FORMAT_UNKNOWN && n_planes > 0) {
    /* assuming pylon formats come in a single plane */
    for (guint p = 0; p < n_planes; p++) {
      stride[p] = pylon_meta->stride;
    }

    gst_buffer_add_video_meta_full(buf, GST_VIDEO_FRAME_FLAG_NONE, format,
                                   width, height, n_planes,
                                   self->video_info.offset, stride);
  }
}

/* Without GstVideoMeta downstream assumes the tight stride of the negotiated
 * format. If the camera pads rows, repack into a tightly packed buffer. */
static GstBuffer* gst_pylon_src_repack_padded(GstPylonSrc* self,
                                              GstBuffer* buf) {
  auto& impl = gst_pylon_src_impl(self);
  GstBuffer* out = gst_pylon_repack_padded_buffer(
      &self->video_info, self->downstream_video_meta, impl.repack_pool, buf);
  if (out != buf) {
    GST_LOG_OBJECT(self, "Repacked padded frame to tight stride");
  }
  return out;
}

/* ask the subclass to create a buffer with offset and size, the default
 * implementation will call alloc and fill. */
static GstFlowReturn gst_pylon_src_create(GstPushSrc* src, GstBuffer** buf) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  return TranslateExceptions(
      self, "Failed to create buffer.", GST_FLOW_ERROR, [&]() -> GstFlowReturn {
        auto& impl = gst_pylon_src_impl(self);
        UniqueGError error;
        gboolean pylon_ret = TRUE;
        GstPylonCaptureErrorEnum capture_error = PROP_CAPTURE_ERROR_DEFAULT;
        GstClockTime arrival_clock_time = GST_CLOCK_TIME_NONE;

        {
          ScopedGstObjectLock obj_lock(self);
          capture_error = self->capture_error;
        }

        for (;;) {
          GError* raw_err = nullptr;
          pylon_ret = impl.session->Capture(buf, capture_error,
                                            &arrival_clock_time, &raw_err);
          error.reset(raw_err);
          if (!pylon_ret || !g_atomic_int_get(&self->rate_changed)) break;
          // A child write raced the blocking grab. Negotiate before delivery.
          gst_clear_buffer(buf);
          if (!gst_base_src_negotiate(GST_BASE_SRC(self)))
            return GST_FLOW_NOT_NEGOTIATED;
        }

        if (pylon_ret == FALSE) {
          if (error) {
            GST_ELEMENT_ERROR(self, LIBRARY, FAILED,
                              ("Failed to create buffer."),
                              ("%s", error->message));
            return GST_FLOW_ERROR;
          }
          GST_DEBUG_OBJECT(self, "Capture interrupted for flush/unlock");
          return GST_FLOW_FLUSHING;
        }

        *buf = gst_pylon_src_repack_padded(self, *buf);
        gst_pylon_src_add_metadata(self, *buf, arrival_clock_time);

        GST_LOG_OBJECT(self, "Created buffer %" GST_PTR_FORMAT, (gpointer)*buf);
        return GST_FLOW_OK;
      });
}

static void gst_pylon_src_on_framerate_changed(gpointer user_data,
                                               gdouble fps) {
  GstPylonSrc* self = GST_PYLON_SRC(user_data);
  if (!self) {
    return;
  }

  (void)fps;
  g_atomic_int_set(&self->rate_changed, TRUE);
  gst_pad_mark_reconfigure(GST_BASE_SRC_PAD(self));
}

static gboolean gst_pylon_src_execute_command_action(
    GstPylonSrc* self, const gchar* command_name) {
  return TranslateExceptions(self, nullptr, FALSE, [&]() -> gboolean {
    UniqueGError start_error;
    UniqueGError cmd_error;
    gboolean started = TRUE;
    gboolean ok = FALSE;

    {
      ScopedGMutexLock lock(self->session_lock);
      auto& impl = gst_pylon_src_impl(self);
      if (!impl.session) {
        GError* raw_err = nullptr;
        started = gst_pylon_src_start_locked(self, &raw_err);
        start_error.reset(raw_err);
      }
      if (started) {
        GError* raw_err = nullptr;
        ok = impl.session->ExecuteCommand(command_name, &raw_err);
        cmd_error.reset(raw_err);
      }
    }

    if (!started) {
      GST_ELEMENT_ERROR(
          self, LIBRARY, FAILED, ("Failed to start camera."),
          ("%s", start_error ? start_error->message : "Unknown error"));
      GST_ERROR_OBJECT(
          self, "Cannot execute command \"%s\": camera is not initialized",
          command_name ? command_name : "(null)");
      return FALSE;
    }

    if (!ok && cmd_error) {
      GST_WARNING_OBJECT(self, "execute-command \"%s\" failed: %s",
                         command_name ? command_name : "(null)",
                         cmd_error->message);
    }
    return ok;
  });
}

static guint gst_pylon_src_child_proxy_get_children_count(
    GstChildProxy* child_proxy) {
  (void)child_proxy;
  return sizeof(gst_pylon_src_child_proxy_names) / sizeof(gchar*);
}

static GObject* gst_pylon_src_child_proxy_get_child_by_name(
    GstChildProxy* child_proxy, const gchar* name) {
  GstPylonSrc* self = GST_PYLON_SRC(child_proxy);

  return TranslateExceptions(
      self, "Failed to start camera.", static_cast<GObject*>(nullptr),
      [&]() -> GObject* {
        const guint property_id = gst_pylon_src_child_name_to_property_id(name);

        GST_DEBUG_OBJECT(self, "Looking for child \"%s\"", name);

        if (property_id == PROP_0) {
          GST_ERROR_OBJECT(
              self,
              "No child named \"%s\". Use \"cam\" or \"stream\"  instead.",
              name);
          return nullptr;
        }

        UniqueGError start_error;
        gboolean started = FALSE;
        GObject* obj = nullptr;
        {
          ScopedGMutexLock lock(self->session_lock);
          GError* raw_err = nullptr;
          started = gst_pylon_src_start_locked(self, &raw_err);
          start_error.reset(raw_err);
          if (started) {
            obj = gst_pylon_src_ref_child(self, property_id);
          }
        }

        if (!started) {
          GST_ELEMENT_ERROR(
              self, LIBRARY, FAILED, ("Failed to start camera."),
              ("%s", start_error ? start_error->message : "Unknown error"));
          GST_ERROR_OBJECT(
              self,
              "Please specify a camera before attempting to set Pylon "
              "device properties");
          return nullptr;
        }

        return obj;
      });
}

static GObject* gst_pylon_src_child_proxy_get_child_by_index(
    GstChildProxy* child_proxy, guint index) {
  GstPylonSrc* self = GST_PYLON_SRC(child_proxy);
  GObject* obj = NULL;

  GST_DEBUG_OBJECT(self, "Looking for child at index \"%d\"", index);

  if (index >= gst_pylon_src_child_proxy_get_children_count(child_proxy)) {
    GST_ERROR_OBJECT(
        self, "No child at index \"%d\". Use a valid child index instead.",
        index);
    goto done;
  }

  obj = gst_pylon_src_child_proxy_get_child_by_name(
      child_proxy, gst_pylon_src_child_proxy_names[index]);

done:
  return obj;
}

static void gst_pylon_src_child_proxy_init(GstChildProxyInterface* iface) {
  iface->get_child_by_name = gst_pylon_src_child_proxy_get_child_by_name;
  iface->get_child_by_index = gst_pylon_src_child_proxy_get_child_by_index;
  iface->get_children_count = gst_pylon_src_child_proxy_get_children_count;
}
