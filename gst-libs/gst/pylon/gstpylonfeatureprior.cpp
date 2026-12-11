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

#include "gstpylondebug.h"
#include "gstpylonfeatureprior.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

namespace {

template <typename Rule>
struct RuleEntry {
  std::string_view name;
  Rule rule;
};

template <std::size_t N>
constexpr bool is_sorted_names(const std::array<std::string_view, N> &arr) {
  for (std::size_t i = 1; i < N; ++i) {
    if (!(arr[i - 1] < arr[i])) {
      return false;
    }
  }
  return true;
}

template <typename Rule, std::size_t N>
constexpr bool is_sorted_rules(const std::array<RuleEntry<Rule>, N> &arr) {
  for (std::size_t i = 1; i < N; ++i) {
    if (!(arr[i - 1].name < arr[i].name)) {
      return false;
    }
  }
  return true;
}

template <std::size_t N>
bool contains_sorted(const std::array<std::string_view, N> &arr,
                     std::string_view key) {
  const auto it = std::lower_bound(arr.begin(), arr.end(), key);
  return it != arr.end() && *it == key;
}

template <typename Rule, std::size_t N>
const Rule *find_sorted_rule(const std::array<RuleEntry<Rule>, N> &arr,
                             std::string_view key) {
  const auto it =
      std::lower_bound(arr.begin(), arr.end(), key,
                       [](const RuleEntry<Rule> &entry, std::string_view k) {
                         return entry.name < k;
                       });
  if (it != arr.end() && it->name == key) {
    return &it->rule;
  }
  return nullptr;
}

/* Check for the structured DeviceFirmwareVersion format exposed by
 * second-generation Basler cameras: "p=.../s=.../v=...". */
bool is_structured_firmware_version(std::string_view fw_version) {
  if (fw_version.rfind("p=", 0) != 0) {
    return false;
  }
  const auto s_pos = fw_version.find("/s=");
  if (s_pos == std::string_view::npos) {
    return false;
  }
  const auto v_pos = fw_version.find("/v=", s_pos + 3);
  return v_pos != std::string_view::npos;
}

/* Camera families (DeviceFamilyName) that belong exclusively to the
 * second-generation platform. Sorted for binary search. */
constexpr std::array<std::string_view, 4> kGen2ExclusiveFamilies = {
    "ace 2",
    "boost",
    "racer 2",
    "racer 2S",
};
static_assert(is_sorted_names(kGen2ExclusiveFamilies),
              "kGen2ExclusiveFamilies must be strictly sorted");

/* Features that are always locked when TLParamsLocked is set to 1.
 * Sorted for binary search. */
constexpr std::array<std::string_view, 24> kGen2TlAlwaysLocked = {
    "BinningHorizontal",
    "BinningHorizontalMode",
    "BinningVertical",
    "BinningVerticalMode",
    "BslFlatFieldCorrectionMode",
    "BslImageCompressionRatio",
    "BslMultipleROIColumnOffset",
    "BslMultipleROIColumnSize",
    "BslMultipleROIColumnsEnable",
    "BslMultipleROIRowOffset",
    "BslMultipleROIRowSize",
    "BslMultipleROIRowsEnable",
    "BslScalingFactor",
    "ChunkEnable",
    "ChunkModeActive",
    "GenDCStreamingMode",
    "Height",
    "ImageCompressionMode",
    "ImageCompressionRateOption",
    "PixelFormat",
    "TestPayloadFormatMode",
    "UserSetDefault",
    "UserSetSelector",
    "Width",
};
static_assert(is_sorted_names(kGen2TlAlwaysLocked),
              "kGen2TlAlwaysLocked must be strictly sorted");

/* Features whose TLParamsLocked dependency depends on runtime/sensor state
 * (e.g. shutter mode or demosaicing/scaling mode) and therefore still require
 * a live TLParamsLocked probe. Sorted for binary search. */
constexpr std::array<std::string_view, 6> kGen2TlConditionallyLocked = {
    "BslDemosaicingMethod", "ReverseX",    "ReverseY",
    "TriggerActivation",    "TriggerMode", "TriggerSource",
};
static_assert(is_sorted_names(kGen2TlConditionallyLocked),
              "kGen2TlConditionallyLocked must be strictly sorted");

/* Shared integer limit rules common to both generic and 2nd-gen cameras.
 * Sorted for binary search. */
constexpr std::array<RuleEntry<GstPylonIntLimitRule>, 14> kCommonIntRules = {{
    {"AcquisitionBurstFrameCount",
     {GstPylonLimitStrategy::kFixedRange, 1, 1023}},
    {"AutoFunctionAOIHeight", {GstPylonLimitStrategy::kSizeFromSensorHeight}},
    {"AutoFunctionAOIOffsetX", {GstPylonLimitStrategy::kOffsetXFromSensor}},
    {"AutoFunctionAOIOffsetY", {GstPylonLimitStrategy::kOffsetYFromSensor}},
    {"AutoFunctionAOIWidth", {GstPylonLimitStrategy::kSizeFromSensorWidth}},
    {"AutoFunctionROIHeight", {GstPylonLimitStrategy::kSizeFromSensorHeight}},
    {"AutoFunctionROIOffsetX", {GstPylonLimitStrategy::kOffsetXFromSensor}},
    {"AutoFunctionROIOffsetY", {GstPylonLimitStrategy::kOffsetYFromSensor}},
    {"AutoFunctionROIWidth", {GstPylonLimitStrategy::kSizeFromSensorWidth}},
    {"GevSCBWR", {GstPylonLimitStrategy::kFixedRange, 0, 100}},
    {"GevSCBWRA", {GstPylonLimitStrategy::kFixedRange, 1, 512}},
    {"GevSCPD", {GstPylonLimitStrategy::kFixedRange, 0, 50000000}},
    {"OffsetX", {GstPylonLimitStrategy::kOffsetXFromSensor}},
    {"OffsetY", {GstPylonLimitStrategy::kOffsetYFromSensor}},
}};
static_assert(is_sorted_rules(kCommonIntRules),
              "kCommonIntRules must be strictly sorted");

/* Generic-only integer limit rules (overrides / legacy workarounds).
 * Sorted for binary search. */
constexpr std::array<RuleEntry<GstPylonIntLimitRule>, 3> kGenericOnlyIntRules =
    {{
        {"BlackLevel", {GstPylonLimitStrategy::kFixedRange, 0, 4095}},
        {"ExposureTime", {GstPylonLimitStrategy::kFixedRange, 1, 10000000}},
        {"GevSCFTD", {GstPylonLimitStrategy::kFixedRange, 0, 50000000}},
    }};
static_assert(is_sorted_rules(kGenericOnlyIntRules),
              "kGenericOnlyIntRules must be strictly sorted");

/* Second-generation Basler integer limit rules (additions and overrides over
 * kCommonIntRules). Sorted for binary search. */
constexpr std::array<RuleEntry<GstPylonIntLimitRule>, 50> kGen2IntRules = {{
    {"ActionDeviceKey", {GstPylonLimitStrategy::kQueryCurrent}},
    {"ActionGroupKey", {GstPylonLimitStrategy::kQueryCurrent}},
    {"ActionGroupMask", {GstPylonLimitStrategy::kQueryCurrent}},
    {"ActionQueueSize", {GstPylonLimitStrategy::kQueryCurrent}},
    {"ActionSelector", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BinningHorizontal", {GstPylonLimitStrategy::kQueryCurrent}},
    /* Combined binning: BinningVertical range may be locked to
     * BinningHorizontal's current value, so union with BinningHorizontal. */
    {"BinningVertical",
     {GstPylonLimitStrategy::kDerivedFromSiblingBoth, 0, 0,
      "BinningHorizontal"}},
    {"BslFlatFieldCorrectionSetIndex", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslFrequencyConverterMultiplier", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslFrequencyConverterPostDivider",
     {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslFrequencyConverterPreDivider", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslHueRaw", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslPtpPriority1", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslPtpServoLockedThreshold", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslSaturationRaw", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslSerialTransferLength", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslShadingCorrectionROIOffsetX",
     {GstPylonLimitStrategy::kOffsetXFromSensor}},
    {"BslShadingCorrectionROIWidth",
     {GstPylonLimitStrategy::kSizeFromSensorWidth}},
    {"BslSpatialCorrectionStride", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslTwiTargetAddress", {GstPylonLimitStrategy::kQueryCurrent}},
    {"BslTwiTransferLength", {GstPylonLimitStrategy::kQueryCurrent}},
    {"CounterDuration", {GstPylonLimitStrategy::kQueryCurrent}},
    {"CounterValue", {GstPylonLimitStrategy::kQueryCurrent}},
    {"CxpConnectionTestErrorCount", {GstPylonLimitStrategy::kQueryCurrent}},
    {"CxpConnectionTestPacketCount", {GstPylonLimitStrategy::kQueryCurrent}},
    {"CxpErrorCounterValue", {GstPylonLimitStrategy::kQueryCurrent}},
    {"DeviceLinkThroughputLimit", {GstPylonLimitStrategy::kQueryCurrent}},
    {"DigitalShift", {GstPylonLimitStrategy::kQueryCurrent}},
    {"EncoderDivider", {GstPylonLimitStrategy::kQueryCurrent}},
    {"EncoderValue", {GstPylonLimitStrategy::kQueryCurrent}},
    {"GevCurrentDefaultGateway", {GstPylonLimitStrategy::kQueryCurrent}},
    {"GevCurrentIPAddress", {GstPylonLimitStrategy::kQueryCurrent}},
    {"GevCurrentSubnetMask", {GstPylonLimitStrategy::kQueryCurrent}},
    {"GevPersistentDefaultGateway", {GstPylonLimitStrategy::kQueryCurrent}},
    {"GevPersistentIPAddress", {GstPylonLimitStrategy::kQueryCurrent}},
    {"GevPersistentSubnetMask", {GstPylonLimitStrategy::kQueryCurrent}},
    {"GevSCFTD", {GstPylonLimitStrategy::kFixedRange, 0, 4194303}},
    {"GevSCPSPacketSize", {GstPylonLimitStrategy::kQueryCurrent}},
    {"HeightMax", {GstPylonLimitStrategy::kQueryCurrent}},
    {"LUTIndex", {GstPylonLimitStrategy::kQueryCurrent}},
    {"LUTValue", {GstPylonLimitStrategy::kQueryCurrent}},
    {"PayloadSize", {GstPylonLimitStrategy::kQueryCurrent}},
    {"PixelDynamicRangeMax", {GstPylonLimitStrategy::kQueryCurrent}},
    {"PixelDynamicRangeMin", {GstPylonLimitStrategy::kQueryCurrent}},
    {"SensorHeight", {GstPylonLimitStrategy::kQueryCurrent}},
    {"SensorWidth", {GstPylonLimitStrategy::kQueryCurrent}},
    {"TestPendingAck", {GstPylonLimitStrategy::kQueryCurrent}},
    {"UserDefinedValue", {GstPylonLimitStrategy::kQueryCurrent}},
    {"UserOutputValueAll", {GstPylonLimitStrategy::kQueryCurrent}},
    {"WidthMax", {GstPylonLimitStrategy::kQueryCurrent}},
}};
static_assert(is_sorted_rules(kGen2IntRules),
              "kGen2IntRules must be strictly sorted");

/* Shared float limit rules common to both generic and 2nd-gen cameras.
 * Sorted for binary search. */
constexpr std::array<RuleEntry<GstPylonDoubleLimitRule>, 4> kCommonDoubleRules =
    {{
        {"BlackLevel", {GstPylonLimitStrategy::kFixedRange, 0.0, 4095.0}},
        {"BslColorAdjustmentHue",
         {GstPylonLimitStrategy::kFixedRange, -1.0, 1.0}},
        {"BslColorAdjustmentSaturation",
         {GstPylonLimitStrategy::kFixedRange, 0.0, 2.0}},
        {"ExposureTime", {GstPylonLimitStrategy::kFixedRange, 1.0, 1.0e7}},
    }};
static_assert(is_sorted_rules(kCommonDoubleRules),
              "kCommonDoubleRules must be strictly sorted");

/* Second-generation Basler float limit rules (additions over
 * kCommonDoubleRules). Sorted for binary search. */
constexpr std::array<RuleEntry<GstPylonDoubleLimitRule>, 30> kGen2DoubleRules =
    {{
        {"AcquisitionLineRate", {GstPylonLimitStrategy::kQueryCurrent}},
        {"AutoExposureTimeLowerLimit", {GstPylonLimitStrategy::kQueryCurrent}},
        {"AutoExposureTimeUpperLimit",
         {GstPylonLimitStrategy::kDerivedFromSiblingMin, 0.0, 0.0,
          "AutoExposureTimeLowerLimit"}},
        {"AutoGainLowerLimit", {GstPylonLimitStrategy::kQueryCurrent}},
        {"AutoGainUpperLimit",
         {GstPylonLimitStrategy::kDerivedFromSiblingMin, 0.0, 0.0,
          "AutoGainLowerLimit"}},
        {"AutoTargetBrightness", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BalanceRatio", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslBrightness", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslContrast", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslHDRBeyondRatio", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslHue", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslImageCompressionRatio", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslInputFilterTime", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslInputHoldOffTime", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslLineNoiseReduction", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslLineTimeout", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslNoiseReduction", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslPeriodicSignalDelay",
         {GstPylonLimitStrategy::kDerivedFromSiblingMax, 0.0, 0.0,
          "BslPeriodicSignalPeriod"}},
        {"BslPeriodicSignalPeriod", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslPixelCorrectionBeyond", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslSaturation", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslScalingFactor", {GstPylonLimitStrategy::kQueryCurrent}},
        {"BslSharpnessEnhancement", {GstPylonLimitStrategy::kQueryCurrent}},
        {"ColorTransformationValue", {GstPylonLimitStrategy::kQueryCurrent}},
        {"Gain", {GstPylonLimitStrategy::kQueryCurrent}},
        {"Gamma", {GstPylonLimitStrategy::kQueryCurrent}},
        {"TimerDelay", {GstPylonLimitStrategy::kQueryCurrent}},
        {"TimerDuration", {GstPylonLimitStrategy::kQueryCurrent}},
        {"TimerTriggerArmDelay", {GstPylonLimitStrategy::kQueryCurrent}},
        {"TriggerDelay", {GstPylonLimitStrategy::kQueryCurrent}},
    }};
static_assert(is_sorted_rules(kGen2DoubleRules),
              "kGen2DoubleRules must be strictly sorted");

template <class P, class T>
void widen_to_include_current(P &param, T &min_val, T &max_val) {
  if (param.IsReadable()) {
    const T cur = param.GetValue();
    if (cur < min_val) {
      min_val = cur;
    }
    if (cur > max_val) {
      max_val = cur;
    }
  }
}

}  // namespace

GstPylonDeviceProfile gst_pylon_detect_device_profile(
    const std::string &device_family_name,
    const std::string &device_firmware_version) {
  if (contains_sorted(kGen2ExclusiveFamilies, device_family_name)) {
    return GstPylonDeviceProfile::kBaslerGen2;
  }

  /* All Basler 2nd-generation firmware uses the structured
   * "p=.../s=.../v=..." DeviceFirmwareVersion string regardless of family
   * marketing name (dart, ace 2, boost, racer 2, stereo, etc.). */
  if (is_structured_firmware_version(device_firmware_version)) {
    return GstPylonDeviceProfile::kBaslerGen2;
  }

  return GstPylonDeviceProfile::kGeneric;
}

GstPylonDeviceProfile gst_pylon_detect_device_profile(
    GenApi::INodeMap &nodemap) {
  std::string family_name;
  std::string fw_version;

  try {
    Pylon::CStringParameter family_param(nodemap, "DeviceFamilyName");
    if (family_param.IsReadable()) {
      family_name = family_param.GetValue().c_str();
    }
  } catch (const Pylon::GenericException &e) {
    /* StreamGrabber or non-SFNC nodemaps may not expose DeviceFamilyName */
    GST_LOG("DeviceFamilyName unavailable on nodemap: %s", e.GetDescription());
  }

  try {
    Pylon::CStringParameter fw_param(nodemap, "DeviceFirmwareVersion");
    if (fw_param.IsReadable()) {
      fw_version = fw_param.GetValue().c_str();
    }
  } catch (const Pylon::GenericException &e) {
    /* StreamGrabber or non-SFNC nodemaps may not expose DeviceFirmwareVersion
     */
    GST_LOG("DeviceFirmwareVersion unavailable on nodemap: %s",
            e.GetDescription());
  }

  const GstPylonDeviceProfile detected =
      gst_pylon_detect_device_profile(family_name, fw_version);
  GST_DEBUG("Detected device profile %s (DeviceFamilyName='%s', FW='%s')",
            detected == GstPylonDeviceProfile::kBaslerGen2 ? "basler-gen2"
                                                           : "generic",
            family_name.c_str(), fw_version.c_str());
  return detected;
}

GstPylonTlLockBehavior gst_pylon_prior_tl_lock_behavior(
    GstPylonDeviceProfile profile, const std::string &feature_name) {
  if (profile != GstPylonDeviceProfile::kBaslerGen2) {
    return GstPylonTlLockBehavior::kUnknown;
  }

  if (contains_sorted(kGen2TlAlwaysLocked, feature_name)) {
    return GstPylonTlLockBehavior::kLockedPlaying;
  }

  if (contains_sorted(kGen2TlConditionallyLocked, feature_name)) {
    return GstPylonTlLockBehavior::kUnknown;
  }

  return GstPylonTlLockBehavior::kUnlockedPlaying;
}

GstPylonIntLimitRule gst_pylon_prior_int_limit_rule(
    GstPylonDeviceProfile profile, const std::string &feature_name) {
  const GstPylonIntLimitRule *rule =
      (profile == GstPylonDeviceProfile::kBaslerGen2)
          ? find_sorted_rule(kGen2IntRules, feature_name)
          : find_sorted_rule(kGenericOnlyIntRules, feature_name);
  if (!rule) {
    rule = find_sorted_rule(kCommonIntRules, feature_name);
  }
  return rule ? *rule : GstPylonIntLimitRule{};
}

GstPylonDoubleLimitRule gst_pylon_prior_double_limit_rule(
    GstPylonDeviceProfile profile, const std::string &feature_name) {
  if (profile == GstPylonDeviceProfile::kBaslerGen2) {
    if (const GstPylonDoubleLimitRule *rule =
            find_sorted_rule(kGen2DoubleRules, feature_name)) {
      return *rule;
    }
  }
  if (const GstPylonDoubleLimitRule *rule =
          find_sorted_rule(kCommonDoubleRules, feature_name)) {
    return *rule;
  }
  return GstPylonDoubleLimitRule{};
}

gboolean gst_pylon_prior_resolve_int_limits(GstPylonDeviceProfile profile,
                                            GenApi::INode *node,
                                            gint64 &min_out, gint64 &max_out) {
  g_return_val_if_fail(node, FALSE);

  const std::string name(node->GetName().c_str());
  const GstPylonIntLimitRule rule =
      gst_pylon_prior_int_limit_rule(profile, name);
  if (rule.strategy == GstPylonLimitStrategy::kDynamicSearch) {
    return FALSE;
  }

  GenApi::INodeMap *nodemap = node->GetNodeMap();
  Pylon::CIntegerParameter param(node);

  switch (rule.strategy) {
    case GstPylonLimitStrategy::kQueryCurrent:
      min_out = param.GetMin();
      max_out = param.GetMax();
      widen_to_include_current(param, min_out, max_out);
      GST_DEBUG("Prior (QueryCurrent) for %s: [%" G_GINT64_FORMAT
                ", %" G_GINT64_FORMAT "]",
                name.c_str(), min_out, max_out);
      return TRUE;

    case GstPylonLimitStrategy::kFixedRange:
      min_out = rule.fixed_min;
      max_out = rule.fixed_max;
      widen_to_include_current(param, min_out, max_out);
      GST_DEBUG("Prior (FixedRange) for %s: [%" G_GINT64_FORMAT
                ", %" G_GINT64_FORMAT "]",
                name.c_str(), min_out, max_out);
      return TRUE;

    case GstPylonLimitStrategy::kOffsetXFromSensor: {
      Pylon::CIntegerParameter sensor_width(nodemap->GetNode("SensorWidth"));
      Pylon::CIntegerParameter width(nodemap->GetNode("Width"));
      if (sensor_width.IsValid() && width.IsValid()) {
        min_out = 0;
        max_out = sensor_width.GetValue() - width.GetInc();
        widen_to_include_current(param, min_out, max_out);
        GST_DEBUG("Prior (OffsetXFromSensor) for %s: [%" G_GINT64_FORMAT
                  ", %" G_GINT64_FORMAT "]",
                  name.c_str(), min_out, max_out);
        return TRUE;
      }
      return FALSE;
    }

    case GstPylonLimitStrategy::kOffsetYFromSensor: {
      Pylon::CIntegerParameter sensor_height(nodemap->GetNode("SensorHeight"));
      Pylon::CIntegerParameter height(nodemap->GetNode("Height"));
      if (sensor_height.IsValid() && height.IsValid()) {
        min_out = 0;
        max_out = sensor_height.GetValue() - height.GetInc();
        widen_to_include_current(param, min_out, max_out);
        GST_DEBUG("Prior (OffsetYFromSensor) for %s: [%" G_GINT64_FORMAT
                  ", %" G_GINT64_FORMAT "]",
                  name.c_str(), min_out, max_out);
        return TRUE;
      }
      return FALSE;
    }

    case GstPylonLimitStrategy::kSizeFromSensorWidth: {
      Pylon::CIntegerParameter sensor_width(nodemap->GetNode("SensorWidth"));
      if (sensor_width.IsValid()) {
        min_out = param.GetMin();
        max_out = sensor_width.GetValue();
        widen_to_include_current(param, min_out, max_out);
        GST_DEBUG("Prior (SizeFromSensorWidth) for %s: [%" G_GINT64_FORMAT
                  ", %" G_GINT64_FORMAT "]",
                  name.c_str(), min_out, max_out);
        return TRUE;
      }
      return FALSE;
    }

    case GstPylonLimitStrategy::kSizeFromSensorHeight: {
      Pylon::CIntegerParameter sensor_height(nodemap->GetNode("SensorHeight"));
      if (sensor_height.IsValid()) {
        min_out = param.GetMin();
        max_out = sensor_height.GetValue();
        widen_to_include_current(param, min_out, max_out);
        GST_DEBUG("Prior (SizeFromSensorHeight) for %s: [%" G_GINT64_FORMAT
                  ", %" G_GINT64_FORMAT "]",
                  name.c_str(), min_out, max_out);
        return TRUE;
      }
      return FALSE;
    }

    case GstPylonLimitStrategy::kDerivedFromSiblingBoth: {
      Pylon::CIntegerParameter sibling(nodemap->GetNode(rule.sibling_node));
      if (sibling.IsReadable()) {
        min_out = std::min<gint64>(param.GetMin(), sibling.GetMin());
        max_out = std::max<gint64>(param.GetMax(), sibling.GetMax());
        widen_to_include_current(param, min_out, max_out);
        GST_DEBUG("Prior (DerivedFromSiblingBoth) for %s: [%" G_GINT64_FORMAT
                  ", %" G_GINT64_FORMAT "]",
                  name.c_str(), min_out, max_out);
        return TRUE;
      }
      return FALSE;
    }

    default:
      return FALSE;
  }
}

gboolean gst_pylon_prior_resolve_double_limits(GstPylonDeviceProfile profile,
                                               GenApi::INode *node,
                                               gdouble &min_out,
                                               gdouble &max_out) {
  g_return_val_if_fail(node, FALSE);

  const std::string name(node->GetName().c_str());
  const GstPylonDoubleLimitRule rule =
      gst_pylon_prior_double_limit_rule(profile, name);
  if (rule.strategy == GstPylonLimitStrategy::kDynamicSearch) {
    return FALSE;
  }

  GenApi::INodeMap *nodemap = node->GetNodeMap();
  Pylon::CFloatParameter param(node);

  switch (rule.strategy) {
    case GstPylonLimitStrategy::kQueryCurrent:
      min_out = param.GetMin();
      max_out = param.GetMax();
      widen_to_include_current(param, min_out, max_out);
      GST_DEBUG("Prior (QueryCurrent) for %s: [%f, %f]", name.c_str(), min_out,
                max_out);
      return TRUE;

    case GstPylonLimitStrategy::kFixedRange:
      min_out = rule.fixed_min;
      max_out = rule.fixed_max;
      widen_to_include_current(param, min_out, max_out);
      GST_DEBUG("Prior (FixedRange) for %s: [%f, %f]", name.c_str(), min_out,
                max_out);
      return TRUE;

    case GstPylonLimitStrategy::kDerivedFromSiblingMin: {
      Pylon::CFloatParameter sibling(nodemap->GetNode(rule.sibling_node));
      if (sibling.IsReadable()) {
        min_out = std::min<gdouble>(param.GetMin(), sibling.GetMin());
        max_out = std::max<gdouble>(param.GetMax(), sibling.GetMax());
        widen_to_include_current(param, min_out, max_out);
        GST_DEBUG("Prior (DerivedFromSiblingMin) for %s: [%f, %f]",
                  name.c_str(), min_out, max_out);
        return TRUE;
      }
      return FALSE;
    }

    case GstPylonLimitStrategy::kDerivedFromSiblingMax: {
      Pylon::CFloatParameter sibling(nodemap->GetNode(rule.sibling_node));
      if (sibling.IsReadable()) {
        min_out = 0.0;
        max_out = std::max<gdouble>(param.GetMax(), sibling.GetMax());
        widen_to_include_current(param, min_out, max_out);
        GST_DEBUG("Prior (DerivedFromSiblingMax) for %s: [%f, %f]",
                  name.c_str(), min_out, max_out);
        return TRUE;
      }
      return FALSE;
    }

    default:
      return FALSE;
  }
}
