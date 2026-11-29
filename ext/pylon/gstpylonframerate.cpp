/* Copyright (C) 2026 Basler AG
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

#include "gstpylonframerate.h"

#include <algorithm>
#include <cmath>

// TriggerMode is selected by TriggerSelector. The active trigger can be
// different from the selector an application last used.
bool gst_pylon_has_active_trigger(GenApi::INodeMap& map) {
  Pylon::CEnumParameter mode(map, "TriggerMode");
  if (mode.GetValueOrDefault("Off") == "On") return true;
  Pylon::CEnumParameter selector(map, "TriggerSelector");
  if (!selector.IsWritable() || !selector.IsReadable()) return false;
  auto saved = selector.GetValue();
  GenApi::StringList_t selectors;
  selector.GetSettableValues(selectors);
  bool active = false;
  try {
    for (const auto& value : selectors) {
      selector.SetValue(value);
      if (mode.GetValueOrDefault("Off") == "On") {
        active = true;
        break;
      }
    }
  } catch (...) {
    selector.TrySetValue(saved);
    throw;
  }
  selector.SetValue(saved);
  return active;
}

static void attach_resulting_framerate(Pylon::CFloatParameter& rate,
                                       GenApi::INodeMap& map) {
  rate.Attach(map, "BslResultingAcquisitionFrameRate");
  if (!rate.IsReadable()) rate.Attach(map, "ResultingFrameRate");
  if (!rate.IsReadable()) rate.Attach(map, "ResultingFrameRateAbs");
}

bool gst_pylon_configure_framerate(GenApi::INodeMap& map, bool modern,
                                   GstPylonRateSettings settings, gint num,
                                   gint den, GError** error) {
  // Caps describe nominal delivery cadence for triggered capture. Even a
  // small difference between trigger and camera clocks can lose frames if
  // we turn that nominal value into a hardware acquisition limit.
  if (!num || gst_pylon_has_active_trigger(map)) return true;
  Pylon::CBooleanParameter enable(map, "AcquisitionFrameRateEnable");
  Pylon::CFloatParameter rate(
      map, modern ? "AcquisitionFrameRate" : "AcquisitionFrameRateAbs");
  const double requested = static_cast<double>(num) / den;

  if (settings.enable == GstPylonRateSource::Default &&
      !enable.GetValueOrDefault(true))
    enable.SetValue(true);

  auto source = settings.rate;
  const bool caps_owned = source == GstPylonRateSource::Default &&
                          settings.enable == GstPylonRateSource::Default;
  if (!enable.GetValueOrDefault(true)) {
    // The acquisition-rate register is inactive in unrestricted free run.
    attach_resulting_framerate(rate, map);
    source = settings.enable;
  } else if (source == GstPylonRateSource::Default && rate.IsWritable()) {
    rate.SetValue(requested);
    // A value the plugin just wrote is not a conflict. Cameras may quantize
    // the period (CamEmu reports 23.98 for 24000/1001).
    return true;
  }

  const double actual = rate.GetValueOrDefault(-1);
  // Allow floating point roundoff, typical period quantization, and half a
  // discrete camera increment when the node reports one.
  double tolerance = std::max(requested * 1e-5, 0.01);
  if (rate.IsReadable() && rate.HasInc())
    tolerance = std::max(tolerance, rate.GetInc() / 2);
  if (!std::isfinite(actual) || actual <= 0 ||
      std::abs(actual - requested) > tolerance) {
    const char* origin = "caps";
    const char* hint =
        "Match framerate caps to the camera rate, or leave the "
        "acquisition limiter unset so caps can program it";
    if (source == GstPylonRateSource::Child) {
      origin = "cam::";
      hint =
          "Match framerate caps to cam::AcquisitionFrameRate, change the "
          "property to match caps, or set cam::AcquisitionFrameRateEnable="
          "false";
    } else if (source == GstPylonRateSource::Pfs) {
      origin = "PFS";
      hint =
          "Match framerate caps to the PFS rate, remove "
          "AcquisitionFrameRateEnable/AcquisitionFrameRate from the PFS, or "
          "set cam::AcquisitionFrameRateEnable=false after loading it";
    } else if (caps_owned || source == GstPylonRateSource::Default) {
      hint =
          "The camera cannot deliver the requested framerate with the "
          "current exposure, ROI and bandwidth settings";
    }
    g_set_error(error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION,
                "Requested %d/%d fps, camera reports %.12g fps (%s). %s", num,
                den, actual, origin, hint);
    return false;
  }
  return true;
}

double gst_pylon_preferred_framerate(GenApi::INodeMap& map, bool modern,
                                     GstPylonRateSettings settings) {
  if (settings.rate == GstPylonRateSource::Default &&
      settings.enable == GstPylonRateSource::Default)
    return 0;
  Pylon::CFloatParameter fps;
  Pylon::CBooleanParameter enable(map, "AcquisitionFrameRateEnable");
  if (settings.enable != GstPylonRateSource::Default &&
      !enable.GetValueOrDefault(true)) {
    attach_resulting_framerate(fps, map);
  } else if (settings.rate != GstPylonRateSource::Default) {
    fps.Attach(map,
               modern ? "AcquisitionFrameRate" : "AcquisitionFrameRateAbs");
  }
  return fps.GetValueOrDefault(0);
}
