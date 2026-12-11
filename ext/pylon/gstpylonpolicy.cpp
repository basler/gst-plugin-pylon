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

#include "gst/pylon/gstpylonglibraii.h"
#include "gstpylonpolicy.h"

#include <cstddef>

namespace {

bool is_bayer_structure(const GstStructure* st) {
  return st != nullptr &&
         g_strcmp0(gst_structure_get_name(st), "video/x-bayer") == 0;
}

std::string_view trim_ascii_whitespace(std::string_view s) noexcept {
  auto is_space = [](char c) noexcept {
    return g_ascii_isspace(static_cast<gchar>(c)) != FALSE;
  };
  while (!s.empty() && is_space(s.front())) {
    s.remove_prefix(1);
  }
  while (!s.empty() && is_space(s.back())) {
    s.remove_suffix(1);
  }
  return s;
}

}  // namespace

GstCaps* FixateCaps(GstCaps* caps, const GstPylonFixatePrefs& prefs) {
  g_return_val_if_fail(caps != nullptr, nullptr);

  if (gst_caps_is_fixed(caps) || gst_caps_is_empty(caps)) {
    return caps;
  }

  gint preferred_framerate_num = prefs.preferred_framerate_num;
  gint preferred_framerate_den = prefs.preferred_framerate_den;
  if (prefs.configured_fps > 0.0) {
    gst_util_double_to_fraction(prefs.configured_fps, &preferred_framerate_num,
                                &preferred_framerate_den);
  }

  if (prefs.configured_fps > 0.0) {
    UniqueGstCaps preferred(gst_caps_copy(caps));
    gst_caps_set_simple(preferred.get(), "framerate", GST_TYPE_FRACTION,
                        preferred_framerate_num, preferred_framerate_den, NULL);
    UniqueGstCaps matching(gst_caps_intersect_full(caps, preferred.get(),
                                                   GST_CAPS_INTERSECT_FIRST));
    if (!gst_caps_is_empty(matching.get())) {
      gst_caps_unref(caps);
      caps = matching.release();
    }
  }

  /* Select the structure containing preferred_gst_format when PFS/UserSet
   * configured a specific PixelFormat (e.g. Bayer in structure 1 vs raw in 0).
   */
  guint chosen_idx = 0;
  if (!prefs.preferred_gst_format.empty()) {
    const guint n_structs = gst_caps_get_size(caps);
    for (guint i = 0; i < n_structs; ++i) {
      const GstStructure* cand = gst_caps_get_structure(caps, i);
      const GValue* fmt_val = gst_structure_get_value(cand, "format");
      if (!fmt_val) {
        continue;
      }
      if (G_VALUE_HOLDS_STRING(fmt_val)) {
        if (prefs.preferred_gst_format == g_value_get_string(fmt_val)) {
          chosen_idx = i;
          break;
        }
      } else if (GST_VALUE_HOLDS_LIST(fmt_val)) {
        bool found = false;
        const guint list_len = gst_value_list_get_size(fmt_val);
        for (guint j = 0; j < list_len; ++j) {
          const GValue* item = gst_value_list_get_value(fmt_val, j);
          if (G_VALUE_HOLDS_STRING(item) &&
              prefs.preferred_gst_format == g_value_get_string(item)) {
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

  GstCaps* outcaps = gst_caps_new_empty();
  GstStructure* st =
      gst_structure_copy(gst_caps_get_structure(caps, chosen_idx));
  GstCapsFeatures* features =
      gst_caps_features_copy(gst_caps_get_features(caps, chosen_idx));
  const GValue* width_field = gst_structure_get_value(st, "width");
  gst_caps_unref(caps);

  if (!prefs.preferred_gst_format.empty()) {
    gst_structure_fixate_field_string(st, "format",
                                      prefs.preferred_gst_format.c_str());
  }

  gint preferred_width_adjusted = 0;
  if (is_bayer_structure(st) && width_field != nullptr &&
      GST_VALUE_HOLDS_INT_RANGE(width_field)) {
    preferred_width_adjusted = GST_ROUND_DOWN_4(prefs.preferred_width);
    if (preferred_width_adjusted < gst_value_get_int_range_min(width_field)) {
      preferred_width_adjusted =
          GST_ROUND_DOWN_4(gst_value_get_int_range_max(width_field));
    }
  } else {
    preferred_width_adjusted = prefs.preferred_width;
  }

  gst_structure_fixate_field_nearest_int(st, "width", preferred_width_adjusted);
  gst_structure_fixate_field_nearest_int(st, "height", prefs.preferred_height);
  gst_structure_fixate_field_nearest_fraction(
      st, "framerate", preferred_framerate_num, preferred_framerate_den);

  gst_caps_append_structure_full(outcaps, st, features);

  /* fixate the remainder of the fields */
  outcaps = gst_caps_fixate(outcaps);

  return outcaps;
}

CaptureErrorDecision CaptureErrorDecision::Evaluate(
    GstPylonCaptureErrorEnum policy, gint consecutive_skips,
    gint max_skips) noexcept {
  const gint skips = consecutive_skips < 0 ? 0 : consecutive_skips;
  const gint limit = max_skips < 0 ? 0 : max_skips;

  switch (policy) {
    case ENUM_KEEP:
      return {CaptureErrorAction::Keep, skips, false, false};
    case ENUM_ABORT:
      return {CaptureErrorAction::Abort, skips, false, false};
    case ENUM_SKIP:
      if (skips >= limit) {
        return {CaptureErrorAction::Abort, skips, true, false};
      }
      return {CaptureErrorAction::Skip, skips + 1, false, false};
    default:
      return {CaptureErrorAction::Abort, skips, false, true};
  }
}

PfsRateFields ScanPfsRateFields(std::string_view pfs_text) noexcept {
  PfsRateFields result;
  std::size_t pos = 0;
  while (pos < pfs_text.size()) {
    const std::size_t nl = pfs_text.find('\n', pos);
    const std::string_view line = (nl == std::string_view::npos)
                                      ? pfs_text.substr(pos)
                                      : pfs_text.substr(pos, nl - pos);
    pos = (nl == std::string_view::npos) ? pfs_text.size() : nl + 1;

    const std::size_t tab = line.find('\t');
    if (tab == std::string_view::npos) {
      continue;
    }

    const std::string_view feature = trim_ascii_whitespace(line.substr(0, tab));
    if (feature == "AcquisitionFrameRate" ||
        feature == "AcquisitionFrameRateAbs") {
      result.contains_rate = true;
    } else if (feature == "AcquisitionFrameRateEnable") {
      result.contains_enable = true;
    }
  }
  return result;
}
