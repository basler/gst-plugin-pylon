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
#include "gst/pylon/gstpylonmeta.h"
#include "gst/pylon/gstpylonobject.h"
#include "gstpyloninspect.h"
#include "gstpylonruntime.h"
#include "gstpylonsession.h"
#include "gstpylonsrc.h"
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
#  include "gstpylonsysmembufferfactory.h"
#endif

#include <gst/pylon/gstpylonincludes.h>
#include <gst/video/video.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>

struct _GstPylonSrc {
  GstPushSrc base_pylonsrc;
  GMutex session_lock;
  std::unique_ptr<GstPylonSession> session;
  gint rate_changed;
  GstClockTime duration;
  GstVideoInfo video_info;
  /* Downstream advertised GstVideoMeta support in the allocation query. If it
   * did not, padded frames are repacked to the tight stride. */
  gboolean downstream_video_meta;

  gchar* device_user_name;
  gchar* device_serial_number;
  gint device_index;
  gchar* user_set;
  gchar* pfs_location;
  gboolean enable_correction;
  GstPylonCaptureErrorEnum capture_error;
  guint max_pending_frames;
  guint grab_timeout;
  gboolean auto_reconnect;

#ifdef NVMM_ENABLED
  GstPylonNvsurfaceLayoutEnum nvsurface_layout;
  guint gpu_id;
#endif
};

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
static gboolean gst_pylon_src_start_locked(GstPylonSrc* self);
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

#if GST_CHECK_VERSION(1, 24, 0)
#  define GST_PYLON_SRC_BAYER_FORMATS \
    "rggb, bggr, gbrg, grbg, " \
    "rggb10le, bggr10le, gbrg10le, grbg10le, " \
    "rggb12le, bggr12le, gbrg12le, grbg12le, " \
    "rggb16le, bggr16le, gbrg16le, grbg16le"
#else
#  define GST_PYLON_SRC_BAYER_FORMATS "rggb, bggr, gbrg, grbg"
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
            "format = (string) { " GST_PYLON_SRC_BAYER_FORMATS " }, "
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
  new (&self->session) std::unique_ptr<GstPylonSession>();
  self->duration = GST_CLOCK_TIME_NONE;
  self->device_user_name = PROP_DEVICE_USER_NAME_DEFAULT;
  self->device_serial_number = PROP_DEVICE_SERIAL_NUMBER_DEFAULT;
  self->device_index = PROP_DEVICE_INDEX_DEFAULT;
  self->user_set = PROP_USER_SET_DEFAULT;
  self->pfs_location = PROP_PFS_LOCATION_DEFAULT;
  self->enable_correction = PROP_ENABLE_CORRECTION_DEFAULT;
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
  gboolean enable_correction = FALSE;
  guint grab_timeout = 0;
  gboolean auto_reconnect = FALSE;
#ifdef NVMM_ENABLED
  GstPylonNvsurfaceLayoutEnum nvsurface_layout = PROP_NVSURFACE_LAYOUT_DEFAULT;
  guint gpu_id = PROP_GPU_ID_DEFAULT;
#endif

  GST_LOG_OBJECT(self, "set_property");

  GST_OBJECT_LOCK(self);

  switch (property_id) {
    case PROP_DEVICE_USER_NAME:
      g_free(self->device_user_name);
      self->device_user_name = g_value_dup_string(value);
      break;
    case PROP_DEVICE_SERIAL_NUMBER:
      g_free(self->device_serial_number);
      self->device_serial_number = g_value_dup_string(value);
      break;
    case PROP_DEVICE_INDEX:
      self->device_index = g_value_get_int(value);
      break;
    case PROP_USER_SET:
      g_free(self->user_set);
      self->user_set = g_value_dup_string(value);
      break;
    case PROP_PFS_LOCATION:
      g_free(self->pfs_location);
      self->pfs_location = g_value_dup_string(value);
      break;
    case PROP_ENABLE_CORRECTION:
      self->enable_correction = g_value_get_boolean(value);
      enable_correction = self->enable_correction;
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

  GST_OBJECT_UNLOCK(self);

  /* Propagate live session settings under session_lock (never nested inside
   * GST_OBJECT_LOCK to preserve lock ordering). */
  if (property_id == PROP_ENABLE_CORRECTION ||
      property_id == PROP_GRAB_TIMEOUT || property_id == PROP_AUTO_RECONNECT
#ifdef NVMM_ENABLED
      || property_id == PROP_NVSURFACE_LAYOUT || property_id == PROP_GPU_ID
#endif
  ) {
    g_mutex_lock(&self->session_lock);
    if (self->session) {
      switch (property_id) {
        case PROP_ENABLE_CORRECTION:
          self->session->SetEnableCorrection(enable_correction);
          break;
        case PROP_GRAB_TIMEOUT:
          self->session->SetGrabTimeout(grab_timeout);
          break;
        case PROP_AUTO_RECONNECT:
          self->session->SetAutoReconnect(auto_reconnect);
          break;
#ifdef NVMM_ENABLED
        case PROP_NVSURFACE_LAYOUT:
          self->session->SetNvsurfaceLayout(nvsurface_layout);
          break;
        case PROP_GPU_ID:
          self->session->SetGpuId(gpu_id);
          break;
#endif
        default:
          break;
      }
    }
    g_mutex_unlock(&self->session_lock);
  }
}

static void gst_pylon_src_get_property(GObject* object, guint property_id,
                                       GValue* value, GParamSpec* pspec) {
  GstPylonSrc* self = GST_PYLON_SRC(object);
  GObject* child = NULL;

  GST_LOG_OBJECT(self, "get_property");

  if (property_id == PROP_CAM || property_id == PROP_STREAM) {
    g_mutex_lock(&self->session_lock);
    child = gst_pylon_src_ref_child(self, property_id);
    g_mutex_unlock(&self->session_lock);
    if (child) {
      g_value_take_object(value, child);
    }
    return;
  }

  GST_OBJECT_LOCK(self);

  switch (property_id) {
    case PROP_DEVICE_USER_NAME:
      g_value_set_string(value, self->device_user_name);
      break;
    case PROP_DEVICE_SERIAL_NUMBER:
      g_value_set_string(value, self->device_serial_number);
      break;
    case PROP_DEVICE_INDEX:
      g_value_set_int(value, self->device_index);
      break;
    case PROP_USER_SET:
      g_value_set_string(value, self->user_set);
      break;
    case PROP_PFS_LOCATION:
      g_value_set_string(value, self->pfs_location);
      break;
    case PROP_ENABLE_CORRECTION:
      g_value_set_boolean(value, self->enable_correction);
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

  GST_OBJECT_UNLOCK(self);
}

static void gst_pylon_src_finalize(GObject* object) {
  GstPylonSrc* self = GST_PYLON_SRC(object);

  GST_LOG_OBJECT(self, "finalize");

  /* Clean up any session opened early via GstChildProxy in NULL state if the
   * element was unreffed without ever transitioning READY -> NULL (stop). */
  g_mutex_lock(&self->session_lock);
  if (self->session) {
    gst_pylon_src_discard_session(self);
  }
  self->session.~unique_ptr();
  g_mutex_unlock(&self->session_lock);
  g_mutex_clear(&self->session_lock);

  g_free(self->device_user_name);
  self->device_user_name = NULL;

  g_free(self->device_serial_number);
  self->device_serial_number = NULL;

  g_free(self->user_set);
  self->user_set = NULL;

  g_free(self->pfs_location);
  self->pfs_location = NULL;

  G_OBJECT_CLASS(gst_pylon_src_parent_class)->finalize(object);
}

/* get caps from subclass */
static GstCaps* gst_pylon_src_get_caps(GstBaseSrc* src, GstCaps* filter) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  GstCaps* outcaps = NULL;
  GError* error = NULL;

  g_mutex_lock(&self->session_lock);
  try {
    if (!self->session) {
      outcaps = gst_pad_get_pad_template_caps(GST_BASE_SRC_PAD(self));
      GST_INFO_OBJECT(
          self,
          "Camera not open yet, returning src template caps %" GST_PTR_FORMAT,
          (gpointer)outcaps);
      goto out;
    }

    outcaps = self->session->QueryConfiguration(&error);

    if (outcaps == NULL && error) {
      goto log_gst_error;
    }

    GST_DEBUG_OBJECT(self, "Camera returned caps %" GST_PTR_FORMAT,
                     (gpointer)outcaps);

    if (filter) {
      GstCaps* tmp = outcaps;

      GST_DEBUG_OBJECT(self, "Filtering with %" GST_PTR_FORMAT,
                       (gpointer)filter);

      outcaps = gst_caps_intersect(outcaps, filter);
      gst_caps_unref(tmp);
    }

    GST_INFO_OBJECT(self, "Returning caps %" GST_PTR_FORMAT, (gpointer)outcaps);
  } catch (const GenICam::GenericException& e) {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to get caps."),
                      ("%s", e.GetDescription()));
    if (outcaps) {
      gst_caps_unref(outcaps);
      outcaps = NULL;
    }
    goto out;
  }

  goto out;

log_gst_error:
  if (error) {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to get caps."),
                      ("%s", error->message));
    g_error_free(error);
  } else {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to get caps."),
                      ("Unknown error"));
  }

out:
  g_mutex_unlock(&self->session_lock);
  return outcaps;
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
  GstCaps* outcaps = NULL;
  GstStructure* st = NULL;
  GstCapsFeatures* features = NULL;
  const GValue* width_field = NULL;
  static const gint width_1080p = 1920;
  static const gint height_1080p = 1080;
  gint preferred_framerate_num = 30;
  gint preferred_framerate_den = 1;
  gint preferred_width_adjusted = 0;

  /* get the configured width/height after applying userset and pfs */
  gint preferred_width = width_1080p;
  gint preferred_height = height_1080p;
  std::string preferred_gst_format;
  gdouble configured_fps = 0.0;
  g_mutex_lock(&self->session_lock);
  if (self->session) {
    self->session->GetStartupGeometry(&preferred_width, &preferred_height);
    self->session->GetPreferredCapsValues(&preferred_gst_format,
                                          &configured_fps);
    if (configured_fps > 0.0) {
      gst_util_double_to_fraction(configured_fps, &preferred_framerate_num,
                                  &preferred_framerate_den);
    }
  }
  g_mutex_unlock(&self->session_lock);

  GST_DEBUG_OBJECT(self, "Fixating caps %" GST_PTR_FORMAT, (gpointer)caps);

  if (gst_caps_is_fixed(caps)) {
    GST_DEBUG_OBJECT(self, "Caps are already fixed");
    return caps;
  }

  if (configured_fps > 0) {
    GstCaps* preferred = gst_caps_copy(caps);
    gst_caps_set_simple(preferred, "framerate", GST_TYPE_FRACTION,
                        preferred_framerate_num, preferred_framerate_den, NULL);
    GstCaps* matching =
        gst_caps_intersect_full(caps, preferred, GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref(preferred);
    if (!gst_caps_is_empty(matching)) {
      gst_caps_unref(caps);
      caps = matching;
    } else {
      gst_caps_unref(matching);
    }
  }

  /* Select the structure containing preferred_gst_format when PFS/UserSet
   * configured a specific PixelFormat (e.g. Bayer in structure 1 vs raw in 0).
   */
  guint chosen_idx = 0;
  if (!preferred_gst_format.empty()) {
    const guint n_structs = gst_caps_get_size(caps);
    for (guint i = 0; i < n_structs; ++i) {
      const GstStructure* cand = gst_caps_get_structure(caps, i);
      const GValue* fmt_val = gst_structure_get_value(cand, "format");
      if (!fmt_val) {
        continue;
      }
      if (G_VALUE_HOLDS_STRING(fmt_val)) {
        if (preferred_gst_format == g_value_get_string(fmt_val)) {
          chosen_idx = i;
          break;
        }
      } else if (GST_VALUE_HOLDS_LIST(fmt_val)) {
        bool found = false;
        const guint list_len = gst_value_list_get_size(fmt_val);
        for (guint j = 0; j < list_len; ++j) {
          const GValue* item = gst_value_list_get_value(fmt_val, j);
          if (G_VALUE_HOLDS_STRING(item) &&
              preferred_gst_format == g_value_get_string(item)) {
            chosen_idx = i;
            found = true;
            break;
          }
        }
        if (found) {
          break;
        }
      }
    }
  }

  outcaps = gst_caps_new_empty();
  st = gst_structure_copy(gst_caps_get_structure(caps, chosen_idx));
  features = gst_caps_features_copy(gst_caps_get_features(caps, chosen_idx));
  width_field = gst_structure_get_value(st, "width");
  gst_caps_unref(caps);

  if (!preferred_gst_format.empty()) {
    gst_structure_fixate_field_string(st, "format",
                                      preferred_gst_format.c_str());
  }

  if (gst_pylon_src_is_bayer(st) && GST_VALUE_HOLDS_INT_RANGE(width_field)) {
    preferred_width_adjusted = GST_ROUND_DOWN_4(preferred_width);
    if (preferred_width_adjusted < gst_value_get_int_range_min(width_field)) {
      preferred_width_adjusted =
          GST_ROUND_DOWN_4(gst_value_get_int_range_max(width_field));
    }
  } else {
    preferred_width_adjusted = preferred_width;
  }

  gst_structure_fixate_field_nearest_int(st, "width", preferred_width_adjusted);
  gst_structure_fixate_field_nearest_int(st, "height", preferred_height);
  gst_structure_fixate_field_nearest_fraction(
      st, "framerate", preferred_framerate_num, preferred_framerate_den);

  gst_caps_append_structure_full(outcaps, st, features);

  /* fixate the remainder of the fields */
  outcaps = gst_caps_fixate(outcaps);

  GST_INFO_OBJECT(self, "Fixated caps to %" GST_PTR_FORMAT, (gpointer)outcaps);

  return outcaps;
}

// GstBaseSrc can reuse unchanged fixed caps during renegotiation. Reapply
// them when a child write changed the hardware since the last set_caps.
static gboolean gst_pylon_src_negotiate(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  if (!GST_BASE_SRC_CLASS(gst_pylon_src_parent_class)->negotiate(src))
    return FALSE;
  if (!g_atomic_int_get(&self->rate_changed)) return TRUE;

  // Under an active frame trigger, caps are nominal. A limiter write must
  // not stop/restart grabbing and drop a pulse.
  g_mutex_lock(&self->session_lock);
  const gboolean triggered = self->session && self->session->HasActiveTrigger();
  g_mutex_unlock(&self->session_lock);
  if (triggered) {
    g_atomic_int_set(&self->rate_changed, FALSE);
    return TRUE;
  }

  GstCaps* caps = gst_pad_get_current_caps(GST_BASE_SRC_PAD(src));
  if (!caps) return FALSE;
  gboolean ok = gst_pylon_src_set_caps(src, caps);
  gst_caps_unref(caps);
  return ok;
}

static gboolean gst_pylon_src_set_caps(GstBaseSrc* src, GstCaps* caps) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  GstStructure* st = NULL;
  gint numerator = 0;
  gint denominator = 0;
  gint width = 0;
  static const gint byte_alignment = 4;
  gchar* error_msg = NULL;
  GError* error = NULL;
  gboolean ret = FALSE;
  gboolean rate_conflict = FALSE;
  const gchar* action = NULL;
  guint max_pending_frames = PROP_MAX_PENDING_FRAMES_DEFAULT;

  g_mutex_lock(&self->session_lock);
  if (!self->session) {
    action = "configure";
    error_msg = g_strdup("Camera instance not initialised");
    goto error;
  }

  try {
    GST_INFO_OBJECT(self, "Setting new caps: %" GST_PTR_FORMAT, (gpointer)caps);

    st = gst_caps_get_structure(caps, 0);
    gst_structure_get_int(st, "width", &width);

    if (gst_pylon_src_is_bayer(st) && 0 != width % byte_alignment) {
      action = "configure";
      error_msg = g_strdup(
          "Bayer formats require the width to be word aligned (4 bytes).");
      goto error;
    }

    gst_structure_get_fraction(st, "framerate", &numerator, &denominator);

    g_atomic_int_set(&self->rate_changed, FALSE);
    GST_OBJECT_LOCK(self);
    max_pending_frames = self->max_pending_frames;
    GST_OBJECT_UNLOCK(self);

    ret = self->session->Stop(&error);
    if (FALSE == ret && error) {
      action = "stop";
      goto log_error;
    }

    ret = self->session->SetConfiguration(caps, &error);
    if (FALSE == ret && error) {
      action = "configure";
      goto log_error;
    }

    self->session->SetMaxPendingFrames(max_pending_frames);

    ret = self->session->Start(&error);
    if (FALSE == ret && error) {
      action = "start";
      goto log_error;
    }

    GST_OBJECT_LOCK(self);
    if (numerator != 0) {
      self->duration =
          gst_util_uint64_scale(GST_SECOND, denominator, numerator);
    } else {
      self->duration = GST_CLOCK_TIME_NONE;
    }
    GST_OBJECT_UNLOCK(self);
    gst_element_post_message(GST_ELEMENT_CAST(self),
                             gst_message_new_latency(GST_OBJECT_CAST(self)));

    if (gst_pylon_src_is_bayer(st)) {
      gint height = 0;
      gst_video_info_init(&self->video_info);
      gst_structure_get_int(st, "height", &height);
      self->video_info.width = width;
      self->video_info.height = height;
      ret = TRUE;
    } else {
      ret = gst_video_info_from_caps(&self->video_info, caps);
      if (!ret) {
        action = "parse";
        error_msg =
            g_strdup("Failed to parse GstVideoInfo from negotiated caps");
        goto error_after_start;
      }
    }
  } catch (const GenICam::GenericException& e) {
    action = "configure";
    error_msg = g_strdup(e.GetDescription());
    ret = FALSE;
    goto error_after_start;
  } catch (const std::exception& e) {
    action = "configure";
    error_msg = g_strdup(e.what());
    ret = FALSE;
    goto error_after_start;
  }

  goto out;

log_error:
  rate_conflict =
      g_error_matches(error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION);
  error_msg = g_strdup(error->message);
  g_error_free(error);

error_after_start:
  {
    GError* stop_error = NULL;
    if (self->session) {
      self->session->Stop(&stop_error);
      g_clear_error(&stop_error);
    }
  }

error:
  g_mutex_unlock(&self->session_lock);
  if (rate_conflict) {
    GST_ELEMENT_WARNING(self, CORE, NEGOTIATION, ("%s", error_msg),
                        ("Free-running capture requires framerate caps to "
                         "agree with an explicitly activated camera rate "
                         "limiter. Triggered capture treats caps as nominal."));
    GST_ELEMENT_ERROR(self, CORE, NEGOTIATION, ("%s", error_msg), (NULL));
  } else {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to %s camera.", action),
                      ("%s", error_msg));
  }
  g_free(error_msg);
  return ret;

out:
  g_mutex_unlock(&self->session_lock);
  return ret;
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

  if (!self->session) {
    return TRUE;
  }

  const gboolean stopped = self->session->Stop(error);
  self->session.reset();

  return stopped && *error == NULL;
}

static gboolean gst_pylon_src_create_session(GstPylonSrc* self,
                                             GError** error) {
  g_return_val_if_fail(self, FALSE);
  g_return_val_if_fail(error && *error == NULL, FALSE);

  gchar* device_user_name = NULL;
  gchar* device_serial_number = NULL;
  gchar* user_set = NULL;
  gchar* pfs_location = NULL;
  gint device_index = PROP_DEVICE_INDEX_DEFAULT;
  gboolean enable_correction = PROP_ENABLE_CORRECTION_DEFAULT;
  guint grab_timeout = PROP_GRAB_TIMEOUT_DEFAULT;
  gboolean auto_reconnect = PROP_AUTO_RECONNECT_DEFAULT;
#ifdef NVMM_ENABLED
  GstPylonNvsurfaceLayoutEnum nvsurface_layout = PROP_NVSURFACE_LAYOUT_DEFAULT;
  guint gpu_id = PROP_GPU_ID_DEFAULT;
#endif
  std::unique_ptr<GstPylonSession> new_session;

  GST_OBJECT_LOCK(self);
  device_user_name =
      self->device_user_name ? g_strdup(self->device_user_name) : NULL;
  device_serial_number =
      self->device_serial_number ? g_strdup(self->device_serial_number) : NULL;
  user_set = self->user_set ? g_strdup(self->user_set) : NULL;
  pfs_location = self->pfs_location ? g_strdup(self->pfs_location) : NULL;
  device_index = self->device_index;
  enable_correction = self->enable_correction;
  grab_timeout = self->grab_timeout;
  auto_reconnect = self->auto_reconnect;
#ifdef NVMM_ENABLED
  nvsurface_layout = self->nvsurface_layout;
  gpu_id = self->gpu_id;
#endif
  GST_OBJECT_UNLOCK(self);

  try {
    GST_INFO_OBJECT(
        self,
        "Attempting to create camera device with the following configuration:"
        "\n\tname: %s\n\tserial number: %s\n\tindex: %d\n\tuser set: %s "
        "\n\tPFS "
        "filepath: %s \n\tEnable correction: %s.\n"
        "If defined, the PFS file will override the user set configuration.",
        device_user_name, device_serial_number, device_index, user_set,
        pfs_location, ((enable_correction) ? "True" : "False"));

    new_session = GstPylonSession::Create(
        GST_ELEMENT_CAST(self), device_user_name, device_serial_number,
        device_index, user_set, pfs_location, enable_correction, error);
    if (new_session) {
      new_session->SetGrabTimeout(grab_timeout);
      new_session->SetAutoReconnect(auto_reconnect);
      GObject* cam_obj = new_session->RefCamera();
      if (cam_obj) {
        gst_pylon_object_set_framerate_callback(
            cam_obj, gst_pylon_src_on_framerate_changed, self);
        g_object_unref(cam_obj);
      }
#ifdef NVMM_ENABLED
      new_session->SetNvsurfaceLayout(nvsurface_layout);
      new_session->SetGpuId(gpu_id);
#endif
    }
  } catch (const GenICam::GenericException& e) {
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    goto out;
  } catch (const std::exception& e) {
    g_set_error(error, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.what());
    goto out;
  }

  if (!*error) {
    self->session = std::move(new_session);
  }

out:
  new_session.reset();
  g_free(device_user_name);
  g_free(device_serial_number);
  g_free(user_set);
  g_free(pfs_location);
  if (*error) {
    return FALSE;
  }

  return TRUE;
}

static void gst_pylon_src_discard_session(GstPylonSrc* self) {
  if (!self->session) {
    return;
  }

  try {
    GError* cleanup_error = NULL;
    if (!self->session->Stop(&cleanup_error) && cleanup_error) {
      GST_WARNING_OBJECT(self, "Ignoring stop error during cleanup: %s",
                         cleanup_error->message);
      g_error_free(cleanup_error);
    }
  } catch (const GenICam::GenericException& e) {
    GST_WARNING_OBJECT(self, "Ignoring exception during cleanup stop: %s",
                       e.GetDescription());
  }

  try {
    self->session.reset();
  } catch (const GenICam::GenericException& e) {
    GST_WARNING_OBJECT(self, "Ignoring exception during cleanup free: %s",
                       e.GetDescription());
  }
}

static GObject* gst_pylon_src_ref_child(GstPylonSrc* self, guint property_id) {
  g_return_val_if_fail(self, NULL);

  if (!self->session) {
    return NULL;
  }

  switch (property_id) {
    case PROP_CAM:
      return self->session->RefCamera();
    case PROP_STREAM:
      return self->session->RefStreamGrabber();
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

/* Caller must hold self->session_lock */
static gboolean gst_pylon_src_start_locked(GstPylonSrc* self) {
  GError* error = NULL;
  gboolean ret = TRUE;
  gboolean same_device = TRUE;
  gchar* user_set = NULL;
  gchar* pfs_location = NULL;
  gboolean enable_correction = PROP_ENABLE_CORRECTION_DEFAULT;

  GST_OBJECT_LOCK(self);
  same_device = self->session && self->session->MatchesRequestedDevice(
                                     self->device_index, self->device_user_name,
                                     self->device_serial_number);
  user_set = self->user_set ? g_strdup(self->user_set) : NULL;
  pfs_location = self->pfs_location ? g_strdup(self->pfs_location) : NULL;
  enable_correction = self->enable_correction;
  GST_OBJECT_UNLOCK(self);

  if (same_device) {
    GST_INFO_OBJECT(
        self, "Reusing open device; ensuring user-set/PFS/enable-correction");
    ret = self->session->EnsureConfigured(user_set, pfs_location,
                                          enable_correction, &error);
    g_free(user_set);
    g_free(pfs_location);
    if (!ret || error) {
      goto log_gst_error;
    }
    goto out;
  }

  g_free(user_set);
  g_free(pfs_location);

  try {
    if (self->session) {
      if (!gst_pylon_src_teardown_session(self, &error)) {
        ret = FALSE;
        goto log_gst_error;
      }
    }

    if (!gst_pylon_src_create_session(self, &error)) {
      ret = FALSE;
      goto log_gst_error;
    }

    GST_OBJECT_LOCK(self);
    self->duration = GST_CLOCK_TIME_NONE;
    GST_OBJECT_UNLOCK(self);
  } catch (const GenICam::GenericException& e) {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to start camera."),
                      ("%s", e.GetDescription()));
    ret = FALSE;
    goto out;
  }

  goto out;

log_gst_error:
  gst_pylon_src_discard_session(self);
  if (error) {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to start camera."),
                      ("%s", error->message));
    g_error_free(error);
  } else {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to start camera."),
                      ("Unknown error"));
  }

out:
  return ret;
}

/* start and stop processing, ideal for opening/closing the resource */
static gboolean gst_pylon_src_start(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  g_mutex_lock(&self->session_lock);
  const gboolean ret = gst_pylon_src_start_locked(self);
  g_mutex_unlock(&self->session_lock);
  return ret;
}

static gboolean gst_pylon_src_stop(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  GError* error = NULL;
  gboolean ret = TRUE;

  g_mutex_lock(&self->session_lock);
  try {
    GST_INFO_OBJECT(self, "Stopping camera device");

    ret = gst_pylon_src_teardown_session(self, &error);
    if (ret == FALSE && error) {
      GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to close camera."),
                        ("%s", error->message));
      g_error_free(error);
    }
  } catch (const GenICam::GenericException& e) {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to stop camera."),
                      ("%s", e.GetDescription()));
    gst_pylon_src_discard_session(self);
    ret = FALSE;
  }
  g_mutex_unlock(&self->session_lock);

  return ret;
}

/* unlock any pending access to the resource. subclasses should unlock
 * any function ASAP. */
static gboolean gst_pylon_src_unlock(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  GST_LOG_OBJECT(self, "unlock");

  g_mutex_lock(&self->session_lock);
  if (self->session) {
    self->session->InterruptCapture();
  }
  g_mutex_unlock(&self->session_lock);

  return TRUE;
}

static gboolean gst_pylon_src_unlock_stop(GstBaseSrc* src) {
  GstPylonSrc* self = GST_PYLON_SRC(src);

  GST_LOG_OBJECT(self, "unlock_stop");

  g_mutex_lock(&self->session_lock);
  if (self->session) {
    self->session->ClearCaptureInterrupt();
  }
  g_mutex_unlock(&self->session_lock);

  return TRUE;
}

/* notify subclasses of a query */
static gboolean gst_pylon_src_query(GstBaseSrc* src, GstQuery* query) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  gboolean res = FALSE;

  switch (GST_QUERY_TYPE(query)) {
    case GST_QUERY_LATENCY: {
      GstClockTime min_latency;
      GstClockTime max_latency;
      GstClockTime duration;

      GST_OBJECT_LOCK(self);
      duration = self->duration;
      GST_OBJECT_UNLOCK(self);

      if (GST_CLOCK_TIME_NONE == duration) {
        GST_WARNING_OBJECT(
            src, "Can't report latency since framerate is not fixated yet");
        min_latency = 0;
        max_latency = GST_CLOCK_TIME_NONE;
      } else {
        max_latency = min_latency = duration;
      }

      GST_DEBUG_OBJECT(
          self, "report latency min %" GST_TIME_FORMAT " max %" GST_TIME_FORMAT,
          GST_TIME_ARGS(min_latency), GST_TIME_ARGS(max_latency));

      gst_query_set_latency(query, TRUE, min_latency, max_latency);

      res = TRUE;
      break;
    }
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
    case GST_QUERY_CUSTOM: {
      GstStructure* st = gst_query_writable_structure(query);
      if (st && gst_structure_has_name(st, "pylonsrc-test-runtime-use-count")) {
        gst_structure_set(
            st, "count", G_TYPE_UINT,
            static_cast<guint>(GstPylonRuntime::UseCountForTest()), NULL);
        res = TRUE;
      } else if (st && gst_structure_has_name(
                           st, "pylonsrc-test-trigger-disconnect")) {
        g_mutex_lock(&self->session_lock);
        if (self->session) {
          self->session->TestTriggerDisconnect();
          res = TRUE;
        }
        g_mutex_unlock(&self->session_lock);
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
      } else {
        res = GST_BASE_SRC_CLASS(gst_pylon_src_parent_class)->query(src, query);
      }
      break;
    }
#endif
    default:
      res = GST_BASE_SRC_CLASS(gst_pylon_src_parent_class)->query(src, query);
      break;
  }

  return res;
}

/* add time metadata to buffer */
static void gst_pylon_src_add_metadata(GstPylonSrc* self, GstBuffer* buf,
                                       GstClockTime arrival_clock_time) {
  GstClock* clock = NULL;
  GstClockTime abs_time = arrival_clock_time;
  GstClockTime base_time = GST_CLOCK_TIME_NONE;
  GstClockTime timestamp = GST_CLOCK_TIME_NONE;
  GstCaps* ref = NULL;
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

  GST_OBJECT_LOCK(self);
  /* set duration */
  GST_BUFFER_DURATION(buf) = self->duration;

  base_time = GST_ELEMENT(self)->base_time;
  if (!GST_CLOCK_TIME_IS_VALID(abs_time) && (clock = GST_ELEMENT_CLOCK(self))) {
    gst_object_ref(clock);
  }
  GST_OBJECT_UNLOCK(self);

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
  ref = gst_static_caps_get(&pylon_reference_timestamp_caps);
  gst_buffer_add_reference_timestamp_meta(buf, ref, pylon_meta->timestamp,
                                          GST_CLOCK_TIME_NONE);
  gst_caps_unref(ref);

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
  const GstVideoInfo* vi = &self->video_info;
  GstPylonMeta* meta = gst_buffer_get_pylon_meta(buf);

  if (self->downstream_video_meta || !meta || meta->stride == 0 ||
      GST_VIDEO_INFO_FORMAT(vi) == GST_VIDEO_FORMAT_UNKNOWN ||
      GST_VIDEO_INFO_N_PLANES(vi) != 1) {
    return buf;
  }

  const gsize tight = static_cast<gsize>(GST_VIDEO_INFO_PLANE_STRIDE(vi, 0));
  if (meta->stride == tight) {
    return buf;
  }

  const guint height = GST_VIDEO_INFO_HEIGHT(vi);
  const gsize row = std::min<gsize>(tight, meta->stride);
  GstBuffer* out = gst_buffer_new_allocate(NULL, tight * height, NULL);
  GstMapInfo in_map, out_map;

  if (!gst_buffer_map(buf, &in_map, GST_MAP_READ)) {
    gst_buffer_unref(out);
    return buf;
  }
  if (in_map.size < meta->stride * (height - 1) + row ||
      !gst_buffer_map(out, &out_map, GST_MAP_WRITE)) {
    gst_buffer_unmap(buf, &in_map);
    gst_buffer_unref(out);
    return buf;
  }

  for (guint y = 0; y < height; ++y) {
    memcpy(out_map.data + y * tight, in_map.data + y * meta->stride, row);
  }
  gst_buffer_unmap(out, &out_map);
  gst_buffer_unmap(buf, &in_map);

  gst_buffer_copy_into(out, buf,
                       static_cast<GstBufferCopyFlags>(GST_BUFFER_COPY_FLAGS |
                                                       GST_BUFFER_COPY_META),
                       0, -1);
  GstPylonMeta* new_meta = gst_buffer_get_pylon_meta(out);
  if (new_meta) {
    new_meta->stride = tight;
  }
  gst_buffer_unref(buf);
  GST_LOG_OBJECT(self,
                 "Repacked padded frame (stride %" G_GSIZE_FORMAT
                 " -> %" G_GSIZE_FORMAT ")",
                 meta->stride, tight);
  return out;
}

/* ask the subclass to create a buffer with offset and size, the default
 * implementation will call alloc and fill. */
static GstFlowReturn gst_pylon_src_create(GstPushSrc* src, GstBuffer** buf) {
  GstPylonSrc* self = GST_PYLON_SRC(src);
  GError* error = NULL;
  gboolean pylon_ret = TRUE;
  GstFlowReturn ret = GST_FLOW_OK;
  gint capture_error = -1;
  GstClockTime arrival_clock_time = GST_CLOCK_TIME_NONE;

  try {
    GST_OBJECT_LOCK(self);
    capture_error = self->capture_error;
    GST_OBJECT_UNLOCK(self);

    for (;;) {
      pylon_ret = self->session->Capture(
          buf, static_cast<GstPylonCaptureErrorEnum>(capture_error),
          &arrival_clock_time, &error);
      if (!pylon_ret || !g_atomic_int_get(&self->rate_changed)) break;
      // A child write raced the blocking grab. Negotiate before delivery.
      gst_clear_buffer(buf);
      if (!gst_base_src_negotiate(GST_BASE_SRC(self)))
        return GST_FLOW_NOT_NEGOTIATED;
    }

    if (pylon_ret == FALSE) {
      if (error) {
        GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to create buffer."),
                          ("%s", error->message));
        g_error_free(error);
        ret = GST_FLOW_ERROR;
      } else {
        GST_DEBUG_OBJECT(self, "Capture interrupted for flush/unlock");
        ret = GST_FLOW_FLUSHING;
      }
      goto done;
    }

    *buf = gst_pylon_src_repack_padded(self, *buf);
    gst_pylon_src_add_metadata(self, *buf, arrival_clock_time);

    GST_LOG_OBJECT(self, "Created buffer %" GST_PTR_FORMAT, (gpointer)*buf);
  } catch (const GenICam::GenericException& e) {
    GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Failed to create buffer."),
                      ("%s", e.GetDescription()));
    ret = GST_FLOW_ERROR;
  }

done:
  return ret;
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
  g_mutex_lock(&self->session_lock);
  if (!self->session) {
    if (!gst_pylon_src_start_locked(self)) {
      g_mutex_unlock(&self->session_lock);
      GST_ERROR_OBJECT(
          self, "Cannot execute command \"%s\": camera is not initialized",
          command_name ? command_name : "(null)");
      return FALSE;
    }
  }

  GError* error = NULL;
  const gboolean ok = self->session->ExecuteCommand(command_name, &error);
  g_mutex_unlock(&self->session_lock);
  if (!ok && error) {
    GST_WARNING_OBJECT(self, "execute-command \"%s\" failed: %s",
                       command_name ? command_name : "(null)", error->message);
    g_error_free(error);
  }
  return ok;
}

static guint gst_pylon_src_child_proxy_get_children_count(
    GstChildProxy* child_proxy) {
  (void)child_proxy;
  return sizeof(gst_pylon_src_child_proxy_names) / sizeof(gchar*);
}

static GObject* gst_pylon_src_child_proxy_get_child_by_name(
    GstChildProxy* child_proxy, const gchar* name) {
  (void)child_proxy;
  GstPylonSrc* self = GST_PYLON_SRC(child_proxy);
  GObject* obj = NULL;
  const guint property_id = gst_pylon_src_child_name_to_property_id(name);

  GST_DEBUG_OBJECT(self, "Looking for child \"%s\"", name);

  if (property_id == PROP_0) {
    GST_ERROR_OBJECT(
        self, "No child named \"%s\". Use \"cam\" or \"stream\"  instead.",
        name);
    return NULL;
  }

  g_mutex_lock(&self->session_lock);
  if (!gst_pylon_src_start_locked(self)) {
    g_mutex_unlock(&self->session_lock);
    GST_ERROR_OBJECT(self,
                     "Please specify a camera before attempting to set Pylon "
                     "device properties");
    return NULL;
  }

  obj = gst_pylon_src_ref_child(self, property_id);
  g_mutex_unlock(&self->session_lock);

  return obj;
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
