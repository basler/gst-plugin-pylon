/* Copyright (C) 2026 Basler AG
 *
 * Pylon-free unit tests for ext/pylon/gstpylonpolicy.{h,cpp}:
 *  - FixateCaps
 *  - CaptureErrorDecision
 *  - ScanPfsRateFields
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "gstpylonpolicy.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(cond, msg)                                                     \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
      return 1;                                                              \
    }                                                                        \
  } while (0)

namespace {

int test_fixate_already_fixed_and_empty() {
  GstPylonFixatePrefs prefs;

  GstCaps* fixed = gst_caps_from_string(
      "video/x-raw,format=GRAY8,width=640,height=480,framerate=15/1");
  GstCaps* out = FixateCaps(fixed, prefs);
  CHECK(out == fixed, "already-fixed caps returned unchanged");
  CHECK(gst_caps_is_fixed(out), "output remains fixed");
  const GstStructure* st = gst_caps_get_structure(out, 0);
  gint w = 0, h = 0, num = 0, den = 0;
  CHECK(gst_structure_get_int(st, "width", &w) && w == 640,
        "fixed width preserved");
  CHECK(gst_structure_get_int(st, "height", &h) && h == 480,
        "fixed height preserved");
  CHECK(gst_structure_get_fraction(st, "framerate", &num, &den) && num == 15 &&
            den == 1,
        "fixed framerate preserved");
  gst_caps_unref(out);

  GstCaps* empty = gst_caps_new_empty();
  GstCaps* empty_out = FixateCaps(empty, prefs);
  CHECK(empty_out == empty && gst_caps_is_empty(empty_out),
        "empty caps returned safely");
  gst_caps_unref(empty_out);

  return 0;
}

int test_fixate_preferred_format_selection() {
  /* 1. Format list within a single structure */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format={GRAY8,RGB,BGR},width=[64,4096],height=[64,2160],"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_width = 1280;
    prefs.preferred_height = 720;
    prefs.preferred_gst_format = "BGR";

    GstCaps* out = FixateCaps(caps, prefs);
    CHECK(gst_caps_is_fixed(out), "single-struct caps fixated");
    const GstStructure* st = gst_caps_get_structure(out, 0);
    CHECK(g_strcmp0(gst_structure_get_string(st, "format"), "BGR") == 0,
          "preferred format BGR selected from list");
    gint w = 0, h = 0, num = 0, den = 0;
    CHECK(gst_structure_get_int(st, "width", &w) && w == 1280, "width=1280");
    CHECK(gst_structure_get_int(st, "height", &h) && h == 720, "height=720");
    CHECK(gst_structure_get_fraction(st, "framerate", &num, &den) &&
              num == 30 && den == 1,
          "default framerate=30/1");
    gst_caps_unref(out);
  }

  /* 2. Multi-structure caps: Bayer format in structure 1 (list) */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format={GRAY8,RGB},width=[64,4096],height=[64,2160],"
        "framerate=[1/1,60/1];"
        "video/x-bayer,format={rggb,bggr,gbrg},width=[64,4096],"
        "height=[64,2160],framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_gst_format = "bggr";

    GstCaps* out = FixateCaps(caps, prefs);
    CHECK(gst_caps_is_fixed(out), "multi-struct Bayer caps fixated");
    const GstStructure* st = gst_caps_get_structure(out, 0);
    CHECK(g_strcmp0(gst_structure_get_name(st), "video/x-bayer") == 0,
          "selected video/x-bayer structure");
    CHECK(g_strcmp0(gst_structure_get_string(st, "format"), "bggr") == 0,
          "fixated format=bggr");
    gst_caps_unref(out);
  }

  /* 3. Multi-structure caps: single-string format in structure 1 */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format=GRAY8,width=[64,1920],height=[64,1080],"
        "framerate=[1/1,60/1];"
        "video/x-bayer,format=rggb,width=[64,1920],height=[64,1080],"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_gst_format = "rggb";

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    CHECK(g_strcmp0(gst_structure_get_name(st), "video/x-bayer") == 0,
          "selected single-string format structure");
    CHECK(g_strcmp0(gst_structure_get_string(st, "format"), "rggb") == 0,
          "fixated single-string format=rggb");
    gst_caps_unref(out);
  }

  /* 4. Unmatched preferred format falls back to structure 0 */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format={GRAY8,RGB},width=[64,1920],height=[64,1080],"
        "framerate=[1/1,60/1];"
        "video/x-bayer,format={rggb,bggr},width=[64,1920],height=[64,1080],"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_gst_format = "YUY2";

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    CHECK(g_strcmp0(gst_structure_get_name(st), "video/x-raw") == 0,
          "unmatched format falls back to structure 0");
    CHECK(g_strcmp0(gst_structure_get_string(st, "format"), "GRAY8") == 0,
          "falls back to first format in structure 0");
    gst_caps_unref(out);
  }

  /* 5. Caps features preserved (e.g. memory:NVMM) */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw(memory:NVMM),format={GRAY8,RGB},width=[64,1920],"
        "height=[64,1080],framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_gst_format = "RGB";

    GstCaps* out = FixateCaps(caps, prefs);
    GstCapsFeatures* feats = gst_caps_get_features(out, 0);
    CHECK(feats != nullptr && gst_caps_features_contains(feats, "memory:NVMM"),
          "caps features preserved after fixation");
    gst_caps_unref(out);
  }

  return 0;
}

int test_fixate_bayer_4byte_alignment() {
  /* 1. Bayer int-range width rounds down to multiple of 4 */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-bayer,format=rggb,width=[64,1920],height=[64,1080],"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_width = 643;
    prefs.preferred_height = 480;

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    gint w = 0;
    CHECK(gst_structure_get_int(st, "width", &w) && w == 640,
          "Bayer width 643 rounded down to 640");
    gst_caps_unref(out);
  }

  /* 2. Bayer rounded-down width below range min falls back to
   * GST_ROUND_DOWN_4(max) */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-bayer,format=rggb,width=[66,1923],height=[64,1080],"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_width = 65; /* GST_ROUND_DOWN_4(65) = 64 < 66 */
    prefs.preferred_height = 480;

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    gint w = 0;
    CHECK(gst_structure_get_int(st, "width", &w) && w == 1920,
          "Bayer width below min falls back to rounded-down max (1920)");
    gst_caps_unref(out);
  }

  /* 3. Non-Bayer (video/x-raw) width is NOT rounded down */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format=GRAY8,width=[64,1920],height=[64,1080],"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_width = 643;
    prefs.preferred_height = 480;

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    gint w = 0;
    CHECK(gst_structure_get_int(st, "width", &w) && w == 643,
          "raw width 643 is not rounded down");
    gst_caps_unref(out);
  }

  /* 4. Bayer with fixed width (not a range) keeps its fixed width */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-bayer,format=rggb,width=642,height=[64,1080],"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.preferred_width = 643;

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    gint w = 0;
    CHECK(gst_structure_get_int(st, "width", &w) && w == 642,
          "fixed Bayer width 642 preserved");
    gst_caps_unref(out);
  }

  return 0;
}

int test_fixate_framerate_intersection() {
  /* 1. Configured fps selects matching structure via intersection */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format=GRAY8,width=1920,height=1080,"
        "framerate=[1/1,20/1];"
        "video/x-raw,format=RGB,width=1280,height=720,"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.configured_fps = 25.0;

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    gint num = 0, den = 0;
    CHECK(g_strcmp0(gst_structure_get_string(st, "format"), "RGB") == 0,
          "framerate intersection narrowed to structure supporting 25 fps");
    CHECK(gst_structure_get_fraction(st, "framerate", &num, &den) &&
              num == 25 && den == 1,
          "framerate fixated to 25/1");
    gst_caps_unref(out);
  }

  /* 2. Configured fps outside all ranges falls back to nearest framerate */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format=GRAY8,width=640,height=480,"
        "framerate=[1/1,15/1]");
    GstPylonFixatePrefs prefs;
    prefs.configured_fps = 50.0;

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    gint num = 0, den = 0;
    CHECK(gst_structure_get_fraction(st, "framerate", &num, &den) &&
              num == 15 && den == 1,
          "unmatched configured_fps falls back to nearest (15/1)");
    gst_caps_unref(out);
  }

  /* 3. Fractional configured_fps */
  {
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format=GRAY8,width=640,height=480,"
        "framerate=[1/1,60/1]");
    GstPylonFixatePrefs prefs;
    prefs.configured_fps = 29.97;

    GstCaps* out = FixateCaps(caps, prefs);
    const GstStructure* st = gst_caps_get_structure(out, 0);
    gint num = 0, den = 0;
    CHECK(gst_structure_get_fraction(st, "framerate", &num, &den) && den > 0,
          "fractional configured_fps fixated");
    const double actual = static_cast<double>(num) / static_cast<double>(den);
    CHECK(std::fabs(actual - 29.97) < 0.001,
          "fixated fraction matches 29.97 fps");
    gst_caps_unref(out);
  }

  return 0;
}

int test_capture_error_decision() {
  /* 1. ENUM_KEEP */
  {
    const auto d = CaptureErrorDecision::Evaluate(ENUM_KEEP, 0);
    CHECK(d.action == CaptureErrorAction::Keep, "ENUM_KEEP -> Keep");
    CHECK(d.consecutive_skips == 0, "ENUM_KEEP preserves skip count");
    CHECK(!d.max_skips_reached && !d.unknown_policy,
          "ENUM_KEEP has no error flags");
  }

  /* 2. ENUM_ABORT immediate */
  {
    const auto d = CaptureErrorDecision::Evaluate(ENUM_ABORT, 0);
    CHECK(d.action == CaptureErrorAction::Abort, "ENUM_ABORT -> Abort");
    CHECK(d.consecutive_skips == 0, "ENUM_ABORT preserves skip count");
    CHECK(!d.max_skips_reached && !d.unknown_policy,
          "ENUM_ABORT has no max_skips/unknown flags");
  }

  /* 3. ENUM_SKIP increments up to threshold, then aborts */
  {
    gint skips = CaptureErrorDecision::ResetSkips();
    CHECK(skips == 0, "ResetSkips returns 0");

    const gint threshold = 3;
    for (gint i = 1; i <= threshold; ++i) {
      const auto d =
          CaptureErrorDecision::Evaluate(ENUM_SKIP, skips, threshold);
      CHECK(d.action == CaptureErrorAction::Skip, "ENUM_SKIP below threshold");
      CHECK(d.consecutive_skips == i, "skip counter increments by 1");
      CHECK(!d.max_skips_reached && !d.unknown_policy,
            "no abort flags while skipping");
      skips = d.consecutive_skips;
    }

    const auto d_abort =
        CaptureErrorDecision::Evaluate(ENUM_SKIP, skips, threshold);
    CHECK(d_abort.action == CaptureErrorAction::Abort,
          "ENUM_SKIP at threshold -> Abort");
    CHECK(d_abort.consecutive_skips == threshold,
          "skip counter stays at threshold on abort");
    CHECK(d_abort.max_skips_reached && !d_abort.unknown_policy,
          "max_skips_reached set on threshold abort");
  }

  /* 4. Default threshold (100) */
  {
    const auto d99 = CaptureErrorDecision::Evaluate(ENUM_SKIP, 99);
    CHECK(d99.action == CaptureErrorAction::Skip &&
              d99.consecutive_skips == 100 && !d99.max_skips_reached,
          "99th skip succeeds -> counter 100");
    const auto d100 = CaptureErrorDecision::Evaluate(ENUM_SKIP, 100);
    CHECK(d100.action == CaptureErrorAction::Abort &&
              d100.consecutive_skips == 100 && d100.max_skips_reached,
          "100th consecutive skip triggers abort");
  }

  /* 5. Reset on success allows subsequent skips without aborting */
  {
    gint skips = 0;
    skips =
        CaptureErrorDecision::Evaluate(ENUM_SKIP, skips, 2).consecutive_skips;
    skips =
        CaptureErrorDecision::Evaluate(ENUM_SKIP, skips, 2).consecutive_skips;
    CHECK(skips == 2, "reached skip threshold");

    /* Frame succeeds -> reset */
    skips = CaptureErrorDecision::ResetSkips();
    const auto after_reset =
        CaptureErrorDecision::Evaluate(ENUM_SKIP, skips, 2);
    CHECK(after_reset.action == CaptureErrorAction::Skip &&
              after_reset.consecutive_skips == 1,
          "skip succeeds after reset on good frame");
  }

  /* 6. Edge cases: max_skips=0, negative inputs, unknown policy */
  {
    const auto d_zero = CaptureErrorDecision::Evaluate(ENUM_SKIP, 0, 0);
    CHECK(d_zero.action == CaptureErrorAction::Abort &&
              d_zero.max_skips_reached && d_zero.consecutive_skips == 0,
          "max_skips=0 aborts immediately");

    const auto d_over = CaptureErrorDecision::Evaluate(ENUM_SKIP, 10, 5);
    CHECK(d_over.action == CaptureErrorAction::Abort &&
              d_over.max_skips_reached && d_over.consecutive_skips == 10,
          "skips > max_skips aborts");

    const auto d_neg_skips = CaptureErrorDecision::Evaluate(ENUM_SKIP, -3, 2);
    CHECK(d_neg_skips.action == CaptureErrorAction::Skip &&
              d_neg_skips.consecutive_skips == 1,
          "negative consecutive_skips clamped to 0");

    const auto d_neg_limit = CaptureErrorDecision::Evaluate(ENUM_SKIP, 0, -5);
    CHECK(d_neg_limit.action == CaptureErrorAction::Abort &&
              d_neg_limit.max_skips_reached,
          "negative max_skips clamped to 0");

    const auto d_unknown = CaptureErrorDecision::Evaluate(
        static_cast<GstPylonCaptureErrorEnum>(3), 0);
    CHECK(d_unknown.action == CaptureErrorAction::Abort &&
              d_unknown.unknown_policy && !d_unknown.max_skips_reached,
          "unknown policy returns Abort with unknown_policy=true");
  }

  return 0;
}

int test_scan_pfs_rate_fields() {
  /* 1. Empty, blank lines, comments only */
  {
    auto r = ScanPfsRateFields("");
    CHECK(!r.contains_rate && !r.contains_enable,
          "empty string -> false/false");

    r = ScanPfsRateFields(
        "# Pylon Feature Stream\n"
        "\n"
        "   \n"
        "# AcquisitionFrameRate\t30.0\n"
        "# AcquisitionFrameRateEnable\t1\n");
    CHECK(!r.contains_rate && !r.contains_enable,
          "comments (even with tabs) and blank lines ignored");
  }

  /* 2. Space-separated (no tab) lines are ignored */
  {
    auto r = ScanPfsRateFields(
        "AcquisitionFrameRate 30.0\n"
        "AcquisitionFrameRateEnable 1\n");
    CHECK(!r.contains_rate && !r.contains_enable,
          "lines without tab delimiter ignored");
  }

  /* 3. AcquisitionFrameRate alone */
  {
    auto r = ScanPfsRateFields("AcquisitionFrameRate\t30.0\n");
    CHECK(r.contains_rate && !r.contains_enable,
          "AcquisitionFrameRate detected");
  }

  /* 4. AcquisitionFrameRateAbs alone (without trailing newline) */
  {
    auto r = ScanPfsRateFields("AcquisitionFrameRateAbs\t25.5");
    CHECK(r.contains_rate && !r.contains_enable,
          "AcquisitionFrameRateAbs detected without trailing newline");
  }

  /* 5. AcquisitionFrameRateEnable with 0 / 1 / true / false */
  {
    for (const char* val : {"0", "1", "true", "false"}) {
      std::string line = std::string("AcquisitionFrameRateEnable\t") + val;
      auto r = ScanPfsRateFields(line);
      CHECK(!r.contains_rate && r.contains_enable,
            "AcquisitionFrameRateEnable detected regardless of value");
    }
  }

  /* 6. Both rate and enable present, with whitespace and CRLF */
  {
    auto r = ScanPfsRateFields(
        "# Basler ace\r\n"
        "Width\t1920\r\n"
        "  AcquisitionFrameRateEnable  \t0\r\n"
        "  AcquisitionFrameRate\t60.0\r\n"
        "Height\t1080\r\n");
    CHECK(r.contains_rate && r.contains_enable,
          "both rate and enable detected with whitespace and CRLF");
  }

  /* 7. Both AcquisitionFrameRateAbs and AcquisitionFrameRateEnable */
  {
    auto r = ScanPfsRateFields(
        "AcquisitionFrameRateEnable\t1\n"
        "AcquisitionFrameRateAbs\t15.0\n");
    CHECK(r.contains_rate && r.contains_enable, "Abs + Enable both detected");
  }

  /* 8. Similar feature names must NOT match */
  {
    auto r = ScanPfsRateFields(
        "AcquisitionFrameRateResulting\t30.0\n"
        "AcquisitionFrameRateEnabled\t1\n"
        "MyAcquisitionFrameRate\t30.0\n"
        "AcquisitionFrameRateAbsMax\t100.0\n");
    CHECK(!r.contains_rate && !r.contains_enable,
          "similar non-matching feature names rejected");
  }

  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  gst_init(&argc, &argv);

  if (test_fixate_already_fixed_and_empty() != 0) return EXIT_FAILURE;
  if (test_fixate_preferred_format_selection() != 0) return EXIT_FAILURE;
  if (test_fixate_bayer_4byte_alignment() != 0) return EXIT_FAILURE;
  if (test_fixate_framerate_intersection() != 0) return EXIT_FAILURE;
  if (test_capture_error_decision() != 0) return EXIT_FAILURE;
  if (test_scan_pfs_rate_fields() != 0) return EXIT_FAILURE;

  std::printf("ok: all generic_policy tests passed\n");
  return EXIT_SUCCESS;
}
