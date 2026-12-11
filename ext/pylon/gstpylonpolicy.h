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

#pragma once

#include "gstpylontypes.h"

#include <gst/gst.h>

#include <string>
#include <string_view>

struct GstPylonFixatePrefs {
  gint preferred_width = 1920;
  gint preferred_height = 1080;
  gint preferred_framerate_num = 30;
  gint preferred_framerate_den = 1;
  gdouble configured_fps = 0.0;
  std::string preferred_gst_format;
};

/**
 * Fixate negotiation caps according to startup geometry, preferred format,
 * Bayer 4-byte width alignment, and configured framerate intersection.
 *
 * Transfer-full: takes ownership of @caps and returns newly fixated caps
 * (same ownership contract as GstBaseSrcClass::fixate).
 */
GstCaps* FixateCaps(GstCaps* caps, const GstPylonFixatePrefs& prefs);

enum class CaptureErrorAction {
  Keep,
  Skip,
  Abort,
};

/**
 * Pure state-transition result for the capture-error policy
 * (keep / skip / abort) and max-consecutive-skip threshold.
 */
struct CaptureErrorDecision {
  CaptureErrorAction action = CaptureErrorAction::Abort;
  gint consecutive_skips = 0;
  bool max_skips_reached = false;
  bool unknown_policy = false;

  static constexpr gint kDefaultMaxSkips = 100;

  static CaptureErrorDecision Evaluate(
      GstPylonCaptureErrorEnum policy, gint consecutive_skips,
      gint max_skips = kDefaultMaxSkips) noexcept;

  static constexpr gint ResetSkips() noexcept { return 0; }
};

struct PfsRateFields {
  bool contains_rate = false;
  bool contains_enable = false;
};

/**
 * Scan a GenApi PFS persistence snapshot for framerate value
 * (AcquisitionFrameRate / AcquisitionFrameRateAbs) and limiter enable
 * (AcquisitionFrameRateEnable) records.
 */
PfsRateFields ScanPfsRateFields(std::string_view pfs_text) noexcept;
