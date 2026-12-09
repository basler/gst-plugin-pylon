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

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#ifdef NVMM_ENABLED
#  include "cuda_runtime.h"
#  include "gstpylondsnvmmbufferfactory.h"
#endif

#include "gst/pylon/gstpyloncache.h"
#include "gst/pylon/gstpylondebug.h"
#include "gst/pylon/gstpylonformatmapping.h"
#include "gst/pylon/gstpylonincludes.h"
#include "gst/pylon/gstpylonmetaprivate.h"
#include "gst/pylon/gstpylonobject.h"
#include "gst/pylon/gstpylonratewrite.h"
#include "gst/pylon/gstpylontlenumerate.h"
#include "gstpyloncapturehelpers.h"
#include "gstpylondisconnecthandler.h"
#include "gstpylonframerate.h"
#include "gstpylonimagehandler.h"
#include "gstpyloninspect.h"
#include "gstpylonschema.h"
#include "gstpylonsession.h"
#include "gstpylonsysmembufferfactory.h"

#include <algorithm>
#include <exception>
#include <map>
#include <set>
#include <sstream>
#include <vector>

/* retry open camera limits in case of collision with other process */
constexpr int FAILED_OPEN_RETRY_COUNT = 30;
constexpr int FAILED_OPEN_RETRY_WAIT_TIME_MS = 350;

namespace {

// Load and inspect the same snapshot. GenApi persistence records begin with
// the feature name, followed by a tab and optional selector information.
GstPylonRateSettings load_pfs(const char* path, GenApi::INodeMap& map,
                              GstPylonRateSettings settings) {
  gchar* contents = nullptr;
  GError* error = nullptr;
  if (!g_file_get_contents(path, &contents, nullptr, &error)) {
    std::string message(error->message);
    g_error_free(error);
    throw Pylon::GenericException(message.c_str(), __FILE__, __LINE__);
  }
  std::unique_ptr<gchar, decltype(&g_free)> snapshot(contents, g_free);
  bool contains_rate = false;
  bool contains_enable = false;
  std::istringstream records(contents);
  std::string line;
  while (std::getline(records, line)) {
    const auto tab = line.find('\t');
    if (tab == std::string::npos) continue;
    line.resize(tab);
    g_strstrip(line.data());
    if (gst_pylon_is_rate_feature(line.c_str())) contains_rate = true;
    if (!strcmp(line.c_str(), "AcquisitionFrameRateEnable"))
      contains_enable = true;
  }
  auto load = [&] {
    Pylon::CFeaturePersistence::LoadFromString(contents, &map, false);
  };
  if (contains_rate && !contains_enable) {
    gst_pylon_write_explicit_rate(map, load);
  } else {
    load();
  }
  // Only an activated limiter owns free-run negotiation. A Viewer export
  // with AcquisitionFrameRateEnable=0 still loads the dormant rate value,
  // but leaves ownership unset so caps can program free-run.
  Pylon::CBooleanParameter enable(map, "AcquisitionFrameRateEnable");
  const bool activated = enable.GetValueOrDefault(contains_rate);
  if (activated && contains_rate) settings.rate = GstPylonRateSource::Pfs;
  if (activated && (contains_enable || contains_rate))
    settings.enable = GstPylonRateSource::Pfs;
  return settings;
}

int gst_pylon_get_open_retry_count() {
  const gchar* env = g_getenv("PYLONSRC_OPEN_RETRIES");
  if (env && env[0] != '\0') {
    char* endptr = nullptr;
    const long parsed = std::strtol(env, &endptr, 10);
    if (endptr != env && parsed >= 0 && parsed <= 600) {
      return static_cast<int>(parsed);
    }
  }
  return FAILED_OPEN_RETRY_COUNT;
}

gulong gst_pylon_jittered_backoff_us(int retry_idx) {
  /* Parenthesize to survive windows.h min/max macros if NOMINMAX is absent. */
  const int base_ms =
      (std::min)(FAILED_OPEN_RETRY_WAIT_TIME_MS, 100 + retry_idx * 50);
  const int jitter_ms = g_random_int_range(0, 125);
  return static_cast<gulong>(base_ms + jitter_ms) * 1000UL;
}

}  // namespace

std::unique_ptr<GstPylonSession> GstPylonSession::Create(
    GstElement* gstpylonsrc, const gchar* device_user_name,
    const gchar* device_serial_number, gint device_index, const gchar* user_set,
    const gchar* pfs_location, gboolean enable_correction, GError** err) {
  g_return_val_if_fail(err && *err == NULL, nullptr);

  auto session = std::make_unique<GstPylonSession>(gstpylonsrc);
  try {
    session->Open(device_user_name, device_serial_number, device_index,
                  user_set, pfs_location, enable_correction);
  } catch (const GenICam::GenericException& e) {
    GST_ERROR_OBJECT(gstpylonsrc,
                     "GstPylonSession::Create failed opening camera: %s",
                     e.GetDescription());
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    return nullptr;
  } catch (const std::exception& e) {
    GST_ERROR_OBJECT(gstpylonsrc,
                     "GstPylonSession::Create caught std::exception: %s",
                     e.what());
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.what());
    return nullptr;
  }

  return session;
}

GstPylonSession::GstPylonSession(GstElement* element)
    : runtime(GstPylonRuntime::Acquire()), gstpylonsrc(element) {}

GstPylonSession::~GstPylonSession() {
  image_handler.InterruptWaitForImage();
  image_handler.SetClockCallback(nullptr);

  if (gcamera) {
    gst_pylon_object_rebind_nodemap(gcamera, nullptr);
  }
  if (gstream_grabber) {
    gst_pylon_object_rebind_nodemap(gstream_grabber, nullptr);
  }

  {
    std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
    try {
      if (handlers_registered) {
        camera->DeregisterImageEventHandler(&image_handler);
        camera->DeregisterConfiguration(&disconnect_handler);
        handlers_registered = false;
      }
    } catch (const GenICam::GenericException& e) {
      GST_WARNING_OBJECT(gstpylonsrc,
                         "Ignoring handler deregister error during teardown: "
                         "%s",
                         e.GetDescription());
    }
    ReleaseDevice();
  }

  if (negotiated_caps) {
    gst_caps_unref(negotiated_caps);
    negotiated_caps = nullptr;
  }
  InvalidateCapsCache();
  gst_pylon_release_buffer_pool(&copy_pool, &copy_pool_size);

  if (gcamera) {
    gst_object_unparent(GST_OBJECT(gcamera));
  }
  if (gstream_grabber) {
    gst_object_unparent(GST_OBJECT(gstream_grabber));
  }
  g_clear_object(&gcamera);
  g_clear_object(&gstream_grabber);
}

void GstPylonSession::ReleaseDevice() {
  try {
    if (camera->IsGrabbing()) {
      camera->StopGrabbing();
    }
    if (camera->IsOpen()) {
      camera->Close();
    }
    if (camera->IsPylonDeviceAttached()) {
      camera->DestroyDevice();
    }
  } catch (const GenICam::GenericException& e) {
    GST_DEBUG_OBJECT(gstpylonsrc, "Ignoring device release error: %s",
                     e.GetDescription());
  } catch (const std::exception& e) {
    GST_DEBUG_OBJECT(gstpylonsrc, "Ignoring device release error: %s",
                     e.what());
  }
}

void GstPylonSession::AttachAndOpen(const Pylon::CDeviceInfo& device_info,
                                    int retries) {
  Pylon::CTlFactory& factory = Pylon::CTlFactory::GetInstance();
  std::string last_error;

  for (int attempt = 0; attempt <= retries; ++attempt) {
    try {
      camera->Attach(factory.CreateDevice(device_info));
      camera->Open();
      return;
    } catch (const GenICam::GenericException& e) {
      last_error = e.GetDescription();
      if (retries > 0) {
        GST_INFO_OBJECT(gstpylonsrc, "Retrying open of %s (%d/%d): %s",
                        device_info.GetSerialNumber().c_str(), attempt + 1,
                        retries + 1, e.GetDescription());
      }
      ReleaseDevice();
      if (attempt < retries) {
        g_usleep(gst_pylon_jittered_backoff_us(attempt));
      }
    }
  }

  throw Pylon::GenericException(last_error.c_str(), __FILE__, __LINE__);
}

static std::string gst_pylon_query_default_set(
    const Pylon::CBaslerUniversalInstantCamera& camera) {
  std::string set;

  /* Return default for cameras that don't support wake up default sets e.g
   * CamEmulator */
  if (!camera.UserSetDefault.IsReadable() &&
      !camera.UserSetDefaultSelector.IsReadable()) {
    set = "Default";
  } else if (camera.UserSetDefault.IsReadable()) {
    set = std::string(camera.UserSetDefault.ToString());
  } else {
    set = std::string(camera.UserSetDefaultSelector.ToString());
  }

  return set;
}

static void gst_pylon_apply_set(Pylon::CBaslerUniversalInstantCamera& camera,
                                std::string& set) {
  /* If auto or nothing is set, return default config */
  if ("Auto" == set || set.empty()) {
    set = gst_pylon_query_default_set(camera);
  }

  if (camera.UserSetSelector.CanSetValue(set.c_str())) {
    camera.UserSetSelector.SetValue(set.c_str());
  } else {
    GenApi::StringList_t values;
    camera.UserSetSelector.GetSettableValues(values);
    std::string msg = "Invalid user set, has to be one of the following:\n";
    msg += "Auto\n";

    for (const auto& value : values) {
      msg += std::string(value) + "\n";
    }
    throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
  }

  camera.UserSetLoad.Execute();
}

void GstPylonSession::Open(const gchar* device_user_name,
                           const gchar* device_serial_number, gint device_index,
                           const gchar* user_set, const gchar* pfs_location,
                           gboolean enable_correction) {
  requested_device_index = device_index;
  requested_device_user_name = device_user_name ? device_user_name : "";
  requested_device_serial_number =
      device_serial_number ? device_serial_number : "";
  has_applied_config = FALSE;
  applied_user_set = "";
  applied_pfs_location = "";
  applied_enable_correction = enable_correction;

  Pylon::DeviceInfoList_t filter(1);
  Pylon::DeviceInfoList_t device_list;
  Pylon::CDeviceInfo device_info;

  if (device_user_name) {
    filter[0].SetUserDefinedName(device_user_name);
    device_info.SetUserDefinedName(device_user_name);
  }

  if (device_serial_number) {
    filter[0].SetSerialNumber(device_serial_number);
    device_info.SetSerialNumber(device_serial_number);
  }

  const bool skip_tl_active = []() {
    const gchar* env = g_getenv("PYLONSRC_SKIP_TRANSPORT_LAYERS");
    return env && env[0] != '\0';
  }();

  const bool open_by_filter_directly =
      !skip_tl_active &&
      (device_serial_number != nullptr || device_user_name != nullptr) &&
      device_index == -1;

  if (open_by_filter_directly) {
    GST_INFO_OBJECT(gstpylonsrc,
                    "Opening device directly by filter without enumeration");
  } else {
    gst_pylon_enumerate_devices(device_list, &filter);
    GST_INFO_OBJECT(gstpylonsrc, "Enumerated %d matching devices",
                    static_cast<gint>(device_list.size()));

    gint n_devices = device_list.size();
    if (0 == n_devices) {
      throw Pylon::GenericException(
          "No devices found matching the specified criteria", __FILE__,
          __LINE__);
    }

    if (n_devices > 1 && -1 == device_index) {
      std::string msg =
          "At least " + std::to_string(n_devices) +
          " devices match the specified criteria, use "
          "\"device-index\", \"device-serial-number\" or \"device-user-name\""
          " to select one from the following list:\n";

      for (gint i = 0; i < n_devices; i++) {
        msg += "[" + std::to_string(i) +
               "]: " + std::string(device_list.at(i).GetSerialNumber()) + "\t" +
               std::string(device_list.at(i).GetModelName()) + "\t" +
               std::string(device_list.at(i).GetUserDefinedName()) + "\n";
      }
      throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
    }

    if (device_index >= n_devices) {
      std::string msg = "Device index " + std::to_string(device_index) +
                        " exceeds the " + std::to_string(n_devices) +
                        " devices found to match the given criteria";
      throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
    }

    if (1 == n_devices) {
      device_index = 0;
    }

    device_info = device_list.at(device_index);
  }

  GST_INFO_OBJECT(gstpylonsrc, "Selected device %s",
                  device_info.GetSerialNumber().c_str());

  const int max_open_retries = gst_pylon_get_open_retry_count();

  if (open_by_filter_directly) {
    bool attached = false;
    std::string last_error;
    try {
      AttachAndOpen(device_info, 0);
      attached = true;
    } catch (const GenICam::GenericException& e) {
      last_error = e.GetDescription();
    }

    if (!attached) {
      /* Distinguish a non-existent device (fail immediately) from a physical
       * device that is present on the bus but temporarily locked or contended
       * during multi-process startup/handoff. */
      Pylon::DeviceInfoList_t matching_devices;
      gst_pylon_enumerate_devices(matching_devices, &filter);

      if (matching_devices.empty()) {
        std::string msg =
            "No devices found matching the specified criteria: " + last_error;
        throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
      }

      if (matching_devices.size() > 1) {
        std::string msg = "At least " +
                          std::to_string(matching_devices.size()) +
                          " devices match the specified criteria, use "
                          "\"device-index\", \"device-serial-number\" or "
                          "\"device-user-name\" to select one unambiguously";
        throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
      }

      device_info = matching_devices.at(0);
      AttachAndOpen(device_info, max_open_retries);
    }
  } else {
    AttachAndOpen(device_info, max_open_retries);
  }

  GST_INFO_OBJECT(gstpylonsrc, "Camera opened");

  camera->DeviceFeaturePersistenceEnd.TryExecute();
  camera->DeviceRegistersStreamingEnd.TryExecute();
  GST_INFO_OBJECT(gstpylonsrc, "Camera reset to sane state");

  /* Apply initial user-set and/or PFS once at open time instead of loading
   * "Auto" here and immediately reloading in ApplySessionConfig(). */
  if (camera->UserSetSelector.IsWritable()) {
    std::string initial_set = user_set ? user_set : "Auto";
    gst_pylon_apply_set(*camera, initial_set);
    GST_INFO_OBJECT(gstpylonsrc, "Applied initial user set %s",
                    initial_set.c_str());
  }
  applied_user_set = user_set ? user_set : "";
  applied_pfs_location = "";
  has_applied_config = TRUE;

  GstPylonRateSettings rate_settings{};
  if (pfs_location) {
    try {
      rate_settings = load_pfs(pfs_location, camera->GetNodeMap(), {});
      applied_pfs_location = pfs_location;
      GST_INFO_OBJECT(gstpylonsrc, "Loaded initial PFS file %s", pfs_location);
    } catch (const Pylon::GenericException& e) {
      std::string msg = "PFS file error: ";
      msg += e.GetDescription();
      throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
    }
  }

  GstPylonCache camera_feature_cache(
      gst_pylon_camera_schema_cache_key(*camera));
  GstPylonObjectSchema camera_schema =
      gst_pylon_make_camera_schema(*camera, camera_feature_cache);
  gcamera = gst_pylon_object_new_for_schema(camera, camera_schema,
                                            enable_correction, camera_mutex);
  gst_pylon_object_set_rate_settings(gcamera, rate_settings);
  gst_object_set_parent(GST_OBJECT(gcamera), GST_OBJECT(gstpylonsrc));
  g_object_ref(gcamera);
  GST_INFO_OBJECT(gstpylonsrc, "Created camera child object");

  GstPylonCache stream_feature_cache(
      gst_pylon_stream_schema_cache_key(*camera));
  GstPylonObjectSchema stream_schema =
      gst_pylon_make_stream_schema(*camera, stream_feature_cache);
  gstream_grabber = gst_pylon_object_new_for_schema(
      camera, stream_schema, enable_correction, camera_mutex);
  gst_object_set_parent(GST_OBJECT(gstream_grabber), GST_OBJECT(gstpylonsrc));
  g_object_ref(gstream_grabber);
  GST_INFO_OBJECT(gstpylonsrc, "Created stream grabber child object");

  GstElement* elem_for_clock = gstpylonsrc;
  image_handler.SetClockCallback([elem_for_clock]() -> GstClockTime {
    if (!elem_for_clock) {
      return GST_CLOCK_TIME_NONE;
    }
    GstClock* clock = NULL;
    GST_OBJECT_LOCK(elem_for_clock);
    if ((clock = GST_ELEMENT_CLOCK(elem_for_clock))) {
      gst_object_ref(clock);
    }
    GST_OBJECT_UNLOCK(elem_for_clock);
    if (!clock) {
      return GST_CLOCK_TIME_NONE;
    }
    const GstClockTime abs_time = gst_clock_get_time(clock);
    gst_object_unref(clock);
    /* The pipeline may still be distributing base_time while the grab
     * thread runs. Convert this clock sample when the source delivers it. */
    return abs_time;
  });

  camera->RegisterImageEventHandler(
      &image_handler, Pylon::RegistrationMode_Append, Pylon::Cleanup_None);
  disconnect_handler.SetData(gstpylonsrc, &image_handler, &auto_reconnect);
  camera->RegisterConfiguration(
      &disconnect_handler, Pylon::RegistrationMode_Append, Pylon::Cleanup_None);
  handlers_registered = true;
  GST_INFO_OBJECT(gstpylonsrc, "Registered camera event handlers");
}

void GstPylonSession::SetMaxPendingFrames(guint max_pending_frames) {
  image_handler.SetMaxPendingFrames(max_pending_frames);
}

void GstPylonSession::SetGrabTimeout(guint timeout_ms) {
  grab_timeout_ms.store(timeout_ms, std::memory_order_relaxed);
}

void GstPylonSession::SetAutoReconnect(gboolean enable) {
  auto_reconnect.store(enable, std::memory_order_relaxed);
}

void GstPylonSession::RefreshDecompressor() {
  compression_active = false;
  try {
    GenApi::INodeMap& nodemap = camera->GetNodeMap();
    const Pylon::ECompressionMode mode =
        Pylon::CImageDecompressor::GetCompressionMode(nodemap);
    if (mode != Pylon::CompressionMode_Off) {
      decompressor.SetCompressionDescriptor(nodemap);
      compression_active = true;
      GST_INFO_OBJECT(gstpylonsrc,
                      "Initialized Pylon CImageDecompressor (mode=%d)",
                      static_cast<int>(mode));
    } else {
      decompressor.ResetCompressionDescriptor();
    }
  } catch (const GenICam::GenericException& e) {
    /* Cameras without Compression Beyond support or disabled descriptors */
    GST_DEBUG_OBJECT(gstpylonsrc, "Compression Beyond not active: %s",
                     e.GetDescription());
    decompressor.ResetCompressionDescriptor();
    compression_active = false;
  }
}

gboolean GstPylonSession::TryReconnect(GError** err) {
  g_return_val_if_fail(err && *err == NULL, FALSE);

  constexpr int RECONNECT_MAX_ATTEMPTS = 15;
  constexpr int RECONNECT_DELAY_MS = 1000;

  GST_WARNING_OBJECT(gstpylonsrc,
                     "Camera disconnected; attempting auto-reconnect...");

  if (gstpylonsrc) {
    GstStructure* s = gst_structure_new("pylonsrc-reconnect", "status",
                                        G_TYPE_STRING, "reconnecting", NULL);
    gst_element_post_message(
        gstpylonsrc, gst_message_new_element(GST_OBJECT(gstpylonsrc), s));
  }

  {
    std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
    if (gcamera) {
      gst_pylon_object_rebind_nodemap(gcamera, nullptr);
    }
    if (gstream_grabber) {
      gst_pylon_object_rebind_nodemap(gstream_grabber, nullptr);
    }
    InvalidateCapsCache();
    ReleaseDevice();
  }

  Pylon::CDeviceInfo filter_info;
  if (!requested_device_user_name.empty()) {
    filter_info.SetUserDefinedName(requested_device_user_name.c_str());
  }
  if (!requested_device_serial_number.empty()) {
    filter_info.SetSerialNumber(requested_device_serial_number.c_str());
  }

  std::string last_error = "Camera did not reappear within reconnect window";
  for (int attempt = 1; attempt <= RECONNECT_MAX_ATTEMPTS; ++attempt) {
    if (image_handler.IsInterrupted()) {
      return FALSE;
    }

    try {
      Pylon::DeviceInfoList_t filter(1);
      filter[0] = filter_info;
      Pylon::DeviceInfoList_t list;
      gst_pylon_enumerate_devices(list, &filter);

      if (image_handler.IsInterrupted()) {
        return FALSE;
      }

      if (!list.empty()) {
        std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
        const size_t idx =
            (requested_device_index >= 0 &&
             static_cast<size_t>(requested_device_index) < list.size())
                ? static_cast<size_t>(requested_device_index)
                : 0;
        AttachAndOpen(list.at(idx), 0);

        camera->DeviceFeaturePersistenceEnd.TryExecute();
        camera->DeviceRegistersStreamingEnd.TryExecute();

        if (!applied_user_set.empty() || camera->UserSetSelector.IsWritable()) {
          std::string set_to_apply =
              applied_user_set.empty() ? "Auto" : applied_user_set;
          if (camera->UserSetSelector.IsWritable()) {
            gst_pylon_apply_set(*camera, set_to_apply);
          }
        }
        gst_pylon_object_set_rate_settings(gcamera, {});
        if (!applied_pfs_location.empty()) {
          gst_pylon_object_set_rate_settings(
              gcamera,
              load_pfs(applied_pfs_location.c_str(), camera->GetNodeMap(), {}));
        }

        /* Rebind child GObject nodemap pointers under camera_mutex */
        if (gcamera) {
          gst_pylon_object_rebind_nodemap(gcamera, &camera->GetNodeMap());
        }
        if (gstream_grabber) {
          gst_pylon_object_rebind_nodemap(gstream_grabber,
                                          &camera->GetStreamGrabberNodeMap());
        }

        image_handler.ResetForReconnect();

        if (negotiated_caps) {
          GError* cfg_err = NULL;
          if (!SetConfiguration(negotiated_caps, &cfg_err)) {
            if (cfg_err) {
              last_error = cfg_err->message;
              g_error_free(cfg_err);
            }
            throw Pylon::GenericException(last_error.c_str(), __FILE__,
                                          __LINE__);
          }
        }

        GError* start_err = NULL;
        if (!Start(&start_err)) {
          if (start_err) {
            last_error = start_err->message;
            g_error_free(start_err);
          }
          throw Pylon::GenericException(last_error.c_str(), __FILE__, __LINE__);
        }

        if (gstpylonsrc) {
          GstStructure* s = gst_structure_new(
              "pylonsrc-reconnect", "status", G_TYPE_STRING, "reconnected",
              "attempt", G_TYPE_INT, attempt, NULL);
          gst_element_post_message(
              gstpylonsrc, gst_message_new_element(GST_OBJECT(gstpylonsrc), s));
        }
        GST_INFO_OBJECT(gstpylonsrc,
                        "Successfully reconnected camera on attempt %d",
                        attempt);
        return TRUE;
      }
    } catch (const GenICam::GenericException& e) {
      last_error = e.GetDescription();
      std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
      if (gcamera) {
        gst_pylon_object_rebind_nodemap(gcamera, nullptr);
      }
      if (gstream_grabber) {
        gst_pylon_object_rebind_nodemap(gstream_grabber, nullptr);
      }
      try {
        if (camera->IsPylonDeviceAttached()) {
          camera->DestroyDevice();
        }
      } catch (const GenICam::GenericException& cleanup_err) {
        GST_DEBUG_OBJECT(
            gstpylonsrc,
            "Ignoring device cleanup error after reconnect attempt: %s",
            cleanup_err.GetDescription());
      }
    }

    if (!image_handler.WaitInterruptible(RECONNECT_DELAY_MS)) {
      return FALSE;
    }
  }

  g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NOT_FOUND,
              "Connection to camera was lost and auto-reconnect failed: %s",
              last_error.c_str());
  return FALSE;
}

gboolean GstPylonSession::Start(GError** err) {
  g_return_val_if_fail(err && *err == NULL, FALSE);
  std::lock_guard<std::recursive_mutex> lock(*camera_mutex);

  if (camera->IsGrabbing()) {
    return TRUE;
  }

  try {
    RefreshDecompressor();

    /* A frame queue needs every frame from pylon, in order */
    const size_t max_pending_frames = image_handler.GetMaxPendingFrames();
    const Pylon::EGrabStrategy strategy =
        max_pending_frames > 1 ? Pylon::GrabStrategy_OneByOne
                               : Pylon::GrabStrategy_LatestImageOnly;

    /* Pending frames hold pylon grab buffers */
    if (max_pending_frames > 1 && camera->MaxNumBuffer.IsReadable()) {
      const gint64 max_num_buffer = camera->MaxNumBuffer.GetValue();
      if (static_cast<gint64>(max_pending_frames) >= max_num_buffer) {
        GST_WARNING_OBJECT(
            gstpylonsrc,
            "max-pending-frames (%" G_GSIZE_FORMAT
            ") should be well below stream::MaxNumBuffer (%" G_GINT64_FORMAT
            ")",
            static_cast<gsize>(max_pending_frames), max_num_buffer);
      }
    }

    /* Keep buffers in reserve for the grab engine and the pending frame queue.
     * With max_pending_frames=1 this leaves 2 buffers (1 active + 1 queued). */
    int limit = INT_MAX;
    if (camera->MaxNumBuffer.IsReadable()) {
      const gint64 reserve = static_cast<gint64>(max_pending_frames) + 1;
      limit = static_cast<int>(
          (std::max)(gint64{1}, camera->MaxNumBuffer.GetValue() - reserve));
    }
    max_in_flight.store(limit, std::memory_order_relaxed);

    camera->StartGrabbing(strategy, Pylon::GrabLoop_ProvidedByInstantCamera);
  } catch (const Pylon::GenericException& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    return FALSE;
  } catch (const std::exception& e) {
    g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NO_SPACE_LEFT, "%s",
                e.what());
    return FALSE;
  }

  return TRUE;
}

gboolean GstPylonSession::Stop(GError** err) {
  g_return_val_if_fail(err && *err == NULL, FALSE);
  std::lock_guard<std::recursive_mutex> lock(*camera_mutex);

  if (!camera->IsGrabbing()) {
    return TRUE;
  }

  try {
    camera->StopGrabbing();
  } catch (const Pylon::GenericException& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    return FALSE;
  }

  gst_pylon_release_buffer_pool(&copy_pool, &copy_pool_size);

  return TRUE;
}

gboolean GstPylonSession::ApplyUserConfig(const gchar* user_set, GError** err) {
  g_return_val_if_fail(err && *err == NULL, FALSE);
  std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
  InvalidateCapsCache();

  try {
    if (!camera->UserSetSelector.IsWritable()) {
      GST_INFO(
          "UserSet feature not available"
          " camera will start in internal default state");
      applied_user_set = user_set ? user_set : "";
      applied_pfs_location = "";
      has_applied_config = TRUE;

      return TRUE;
    }

    std::string set;
    if (user_set) {
      set = std::string(user_set);
    }

    gst_pylon_apply_set(*camera, set);
    gst_pylon_object_set_rate_settings(gcamera, {});
    applied_user_set = user_set ? user_set : "";
    applied_pfs_location = "";
    has_applied_config = TRUE;
  } catch (const Pylon::GenericException& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    return FALSE;
  }

  return TRUE;
}

gboolean GstPylonSession::LoadPfsConfig(const gchar* pfs_location,
                                        GError** err) {
  g_return_val_if_fail(pfs_location, FALSE);
  g_return_val_if_fail(err && *err == NULL, FALSE);
  std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
  InvalidateCapsCache();

  try {
    gst_pylon_object_set_rate_settings(
        gcamera, load_pfs(pfs_location, camera->GetNodeMap(),
                          gst_pylon_object_get_rate_settings(gcamera)));
    applied_pfs_location = pfs_location;
    has_applied_config = TRUE;
  } catch (const Pylon::GenericException& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "PFS file error: %s", e.GetDescription());
    return FALSE;
  }

  return TRUE;
}

gboolean GstPylonSession::GetStartupGeometry(gint* start_width,
                                             gint* start_height) {
  g_return_val_if_fail(start_height, FALSE);
  g_return_val_if_fail(start_width, FALSE);

  /* Honor cached Width/Height set via cam::Width / cam::Height before start */
  if (gcamera) {
    gint cached_width = -1;
    gint cached_height = -1;
    gst_pylon_object_get_dimension_cache(gcamera, &cached_width,
                                         &cached_height);
    *start_width = cached_width >= 0
                       ? cached_width
                       : static_cast<gint>(camera->Width.GetValue());
    *start_height = cached_height >= 0
                        ? cached_height
                        : static_cast<gint>(camera->Height.GetValue());
    return TRUE;
  }

  *start_height = camera->Height.GetValue();
  *start_width = camera->Width.GetValue();

  return TRUE;
}

gboolean GstPylonSession::GetPreferredCapsValues(
    std::string* preferred_gst_format, gdouble* preferred_fps) {
  if (!camera || !camera->IsOpen()) {
    return FALSE;
  }

  std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
  try {
    GenApi::INodeMap& nodemap = camera->GetNodeMap();
    /* Prefer PFS/UserSet configured PixelFormat when explicitly configured */
    if (preferred_gst_format &&
        (!applied_pfs_location.empty() || !applied_user_set.empty())) {
      Pylon::CEnumParameter pf(nodemap, "PixelFormat");
      if (pf.IsReadable()) {
        const std::string cur_pfnc = pf.GetValue().c_str();
        for (const auto& st_fmt : gst_structure_formats) {
          for (const auto& entry : st_fmt.format_map) {
            if (entry.pfnc_name == cur_pfnc) {
              *preferred_gst_format = entry.gst_name;
              break;
            }
          }
          if (!preferred_gst_format->empty()) {
            break;
          }
        }
      }
    }

    if (preferred_fps && gcamera) {
      *preferred_fps = gst_pylon_preferred_framerate(
          nodemap, camera->GetSfncVersion() >= Pylon::Sfnc_2_0_0,
          gst_pylon_object_get_rate_settings(gcamera));
    }
  } catch (const GenICam::GenericException&) {
    /* fall through */
  }
  return TRUE;
}

gboolean GstPylonSession::HasActiveTrigger() {
  if (!camera || !camera->IsOpen()) return FALSE;
  std::lock_guard<std::recursive_mutex> lock(*camera_mutex);
  try {
    return gst_pylon_has_active_trigger(camera->GetNodeMap());
  } catch (const GenICam::GenericException&) {
    return FALSE;
  }
}

gboolean GstPylonSession::ExecuteCommand(const gchar* command_name,
                                         GError** err) {
  if (!gcamera) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Camera child object is not initialized");
    return FALSE;
  }
  return gst_pylon_object_execute_command(gcamera, command_name, err);
}

void GstPylonSession::InterruptCapture() {
  image_handler.InterruptWaitForImage();
}

void GstPylonSession::ClearCaptureInterrupt() {
  image_handler.ClearInterrupt();
}

void GstPylonSession::SetEnableCorrection(gboolean enable_correction) {
  applied_enable_correction = enable_correction;
  gst_pylon_object_set_enable_correction(gcamera, enable_correction);
  gst_pylon_object_set_enable_correction(gstream_grabber, enable_correction);
}

GObject* GstPylonSession::RefCamera() const {
  return G_OBJECT(g_object_ref(gcamera));
}

GObject* GstPylonSession::RefStreamGrabber() const {
  return G_OBJECT(g_object_ref(gstream_grabber));
}

gboolean GstPylonSession::MatchesRequestedDevice(
    gint device_index, const gchar* device_user_name,
    const gchar* device_serial_number) const {
  std::string user_name = device_user_name ? device_user_name : "";
  std::string serial_number = device_serial_number ? device_serial_number : "";

  return requested_device_index == device_index &&
         requested_device_user_name == user_name &&
         requested_device_serial_number == serial_number;
}

gboolean GstPylonSession::IsConfigApplied(const gchar* user_set,
                                          const gchar* pfs_location,
                                          gboolean enable_correction) const {
  if (!has_applied_config) {
    return FALSE;
  }

  const std::string wanted_user_set = user_set ? user_set : "";
  const std::string wanted_pfs_location = pfs_location ? pfs_location : "";

  return applied_user_set == wanted_user_set &&
         applied_pfs_location == wanted_pfs_location &&
         applied_enable_correction == enable_correction;
}

gboolean GstPylonSession::ApplySessionConfig(const gchar* user_set,
                                             const gchar* pfs_location,
                                             GError** err) {
  g_return_val_if_fail(err && *err == NULL, FALSE);

  if (!ApplyUserConfig(user_set, err)) {
    return FALSE;
  }

  if (!pfs_location) {
    return TRUE;
  }

  return LoadPfsConfig(pfs_location, err);
}

gboolean GstPylonSession::EnsureConfigured(const gchar* user_set,
                                           const gchar* pfs_location,
                                           gboolean enable_correction,
                                           GError** err) {
  g_return_val_if_fail(err && *err == NULL, FALSE);

  if (IsConfigApplied(user_set, pfs_location, enable_correction)) {
    return TRUE;
  }

  SetEnableCorrection(enable_correction);
  // Reloading a different PFS must start from the user set. Otherwise
  // features and rate ownership from the previous file leak into the next.
  if (has_applied_config && applied_user_set == (user_set ? user_set : "") &&
      applied_pfs_location.empty()) {
    if (pfs_location) return LoadPfsConfig(pfs_location, err);
    return TRUE;
  }
  return ApplySessionConfig(user_set, pfs_location, err);
}

void GstPylonSession::InvalidateCapsCache() {
  if (cached_caps) {
    gst_caps_unref(cached_caps);
    cached_caps = nullptr;
  }
}

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
void GstPylonSession::TestTriggerDisconnect() {
  disconnect_handler.OnCameraDeviceRemoved(*camera);
}

void GstPylonSession::TestFailNextGrabs(int count) {
  test_fail_next_grabs.store(count, std::memory_order_relaxed);
}
#endif
