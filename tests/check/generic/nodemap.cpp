/* Copyright (C) 2026 Basler AG
 *
 * Synthetic GenApi XML nodemap unit tests for gst-libs/gst/pylon.
 * Runs without a physical camera or emulator.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "gstpylonframerate.h"

#include <GenApi/GenApi.h>
#include <gst/pylon/gstpylonintrospection.h>
#include <gst/pylon/gstpylonmetaprivate.h>
#include <gst/pylon/gstpylonobject.h>
#include <gst/pylon/gstpylonratewrite.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;

#define CHECK(cond, msg)                       \
  do {                                         \
    if (!(cond)) {                             \
      std::fprintf(stderr, "FAIL: %s\n", msg); \
      failures++;                              \
    } else {                                   \
      std::printf("ok: %s\n", msg);            \
    }                                          \
  } while (0)

static const char* kSyntheticXml = R"XML(<?xml version="1.0" encoding="utf-8"?>
<RegisterDescription ModelName="SyntheticCam" VendorName="Basler"
  StandardNameSpace="None" SchemaMajorVersion="1" SchemaMinorVersion="1"
  SchemaSubMinorVersion="0" MajorVersion="1" MinorVersion="0" SubMinorVersion="0"
  ToolTip="Synthetic test nodemap" ProductGuid="00000000-0000-0000-0000-000000000000"
  VersionGuid="00000000-0000-0000-0000-000000000001"
  xmlns="http://www.genicam.org/GenApi/Version_1_1">

  <Float Name="AcquisitionFrameRateAbs"><Value>25</Value><Min>1</Min><Max>100</Max></Float>
  <Boolean Name="AcquisitionFrameRateEnable"><pValue>RateEnabled</pValue></Boolean>
  <Integer Name="RateEnabled"><Value>1</Value></Integer>
  <Float Name="ResultingFrameRateAbs"><Value>60</Value></Float>
  <Command Name="UserSetLoad"><pValue>CommandRegister</pValue><CommandValue>1</CommandValue></Command>
  <Integer Name="CommandRegister"><Value>0</Value></Integer>
  <Enumeration Name="TriggerMode">
    <EnumEntry Name="Off"><Value>0</Value></EnumEntry>
    <EnumEntry Name="On"><Value>1</Value></EnumEntry>
    <pValue>TriggerEnabled</pValue>
  </Enumeration>
  <Integer Name="TriggerEnabled"><Value>0</Value></Integer>
  <Category Name="Root">
    <pFeature>TestSelector</pFeature>
    <pFeature>TestValue</pFeature>
    <pFeature>MultiChildParent</pFeature>
    <pFeature>WideIntSelector</pFeature>
    <pFeature>WideSelectedVal</pFeature>
  </Category>

  <Enumeration Name="TestSelector">
    <EnumEntry Name="EntryA">
      <Value>0</Value>
    </EnumEntry>
    <EnumEntry Name="EntryB">
      <Value>1</Value>
    </EnumEntry>
    <pValue>TestSelectorReg</pValue>
    <pSelected>TestValue</pSelected>
  </Enumeration>

  <Integer Name="TestSelectorReg">
    <Value>0</Value>
    <Min>0</Min>
    <Max>1</Max>
  </Integer>

  <Integer Name="TestValue">
    <Value>42</Value>
    <Min>0</Min>
    <Max>100</Max>
  </Integer>

  <Integer Name="LockFlag">
    <Value>1</Value>
    <Min>0</Min>
    <Max>1</Max>
  </Integer>

  <Integer Name="UnlockedChild">
    <Value>10</Value>
    <Min>0</Min>
    <Max>100</Max>
  </Integer>

  <Integer Name="LockedChild">
    <pIsLocked>LockFlag</pIsLocked>
    <Value>20</Value>
    <Min>0</Min>
    <Max>100</Max>
  </Integer>

  <Integer Name="MultiChildParent">
    <pValue>UnlockedChild</pValue>
    <Min>0</Min>
    <pMax>LockedChild</pMax>
  </Integer>

  <Integer Name="WideIntSelector">
    <Value>1</Value>
    <Min>1</Min>
    <Max>999999999999</Max>
    <Inc>1</Inc>
    <pSelected>WideSelectedVal</pSelected>
  </Integer>

  <Integer Name="WideSelectedVal">
    <Value>5</Value>
    <Min>0</Min>
    <Max>10</Max>
  </Integer>
</RegisterDescription>
)XML";

static void TestLoadAndValidSelector() {
  GenApi::CNodeMapRef nodemap;
  nodemap._LoadXMLFromString(kSyntheticXml);

  GenApi::INode* sel_node = nodemap._GetNode("TestSelector");
  CHECK(sel_node != nullptr, "synthetic XML loads TestSelector");

  gint64 val = 1;
  gst_pylon_object_set_pylon_selector(*nodemap._Ptr, "TestSelector", val);

  Pylon::CEnumParameter sel(*nodemap._Ptr, "TestSelector");
  CHECK(sel.GetIntValue() == 1,
        "gst_pylon_object_set_pylon_selector selects EntryB");
}

static void TestUnknownSelectorThrowsCleanly() {
  GenApi::CNodeMapRef nodemap;
  nodemap._LoadXMLFromString(kSyntheticXml);

  bool caught = false;
  try {
    gint64 val = 0;
    gst_pylon_object_set_pylon_selector(*nodemap._Ptr, "NonExistentSelector",
                                        val);
  } catch (const GenICam::GenericException&) {
    caught = true;
  }
  CHECK(caught,
        "gst_pylon_object_set_pylon_selector throws GenericException for "
        "unknown selector without null deref");
}

static void TestSecondChildWritableScan() {
  GenApi::CNodeMapRef nodemap;
  nodemap._LoadXMLFromString(kSyntheticXml);

  GenApi::INode* parent = nodemap._GetNode("MultiChildParent");
  CHECK(parent != nullptr, "synthetic XML loads MultiChildParent");
  CHECK(gst_pylon_can_feature_later_be_writable(parent) == TRUE,
        "can_feature_later_be_writable scans beyond first child");
}

static void TestWideIntegerSelectorRegistration() {
  GenApi::CNodeMapRef nodemap;
  nodemap._LoadXMLFromString(kSyntheticXml);

  /* Registering a GstPylonObject schema against a nodemap with an int64-range
   * integer selector must not overflow 32-bit int or throw std::out_of_range.
   */
  GstPylonCache cache("SyntheticWideIntSelCam");
  GstPylonObjectSchema schema;
  schema.device_full_name = "SyntheticWideIntSelCam";
  schema.schema_cache_key = "SyntheticWideIntSelCam";
  schema.feature_cache = &cache;
  schema.nodemap = nodemap._Ptr;

  GType t = gst_pylon_object_register_schema(schema);
  CHECK(t != G_TYPE_INVALID,
        "gst_pylon_object_register_schema succeeds with 64-bit range integer "
        "selector");
  CHECK(g_type_is_a(t, GST_TYPE_PYLON_OBJECT),
        "schema GType derives from GstPylonObject");
  CHECK(g_type_is_a(t, GST_TYPE_OBJECT), "schema GType derives from GstObject");
}

static void TestLegacyFramerate() {
  GenApi::CNodeMapRef nodes;
  nodes._LoadXMLFromString(kSyntheticXml);
  auto& map = *nodes._Ptr;
  GstPylonRateSettings settings{GstPylonRateSource::Pfs,
                                GstPylonRateSource::Pfs};
  CHECK(gst_pylon_preferred_framerate(map, false, settings) == 25,
        "activated PFS rate is preferred");
  CHECK(gst_pylon_configure_framerate(map, false, settings, 25, 1, nullptr),
        "matching activated PFS rate accepted");
  GError* error = nullptr;
  CHECK(!gst_pylon_configure_framerate(map, false, settings, 20, 1, &error),
        "activated PFS rate conflicts with fixed caps");
  CHECK(g_error_matches(error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION) &&
            strstr(error->message, "20/1") && strstr(error->message, "PFS"),
        "conflict names both rates and the PFS origin");
  g_clear_error(&error);
  // Dormant Viewer-style limiter (Enable off) leaves ownership unset.
  CHECK(gst_pylon_configure_framerate(map, false, {}, 20, 1, nullptr),
        "caps can set legacy rate without ownership");
  CHECK(Pylon::CFloatParameter(map, "AcquisitionFrameRateAbs").GetValue() == 20,
        "caps programmed the legacy rate");
  settings = {};
  settings.enable = GstPylonRateSource::Child;
  Pylon::CBooleanParameter enable(map, "AcquisitionFrameRateEnable");
  enable.SetValue(false);
  try {
    gst_pylon_write_explicit_rate(map, [&] {
      CHECK(enable.GetValue(), "limiter is enabled before the numeric write");
      Pylon::CFloatParameter(map, "AcquisitionFrameRateAbs").SetValue(200);
    });
    CHECK(false, "out-of-range rate must fail");
  } catch (const GenICam::GenericException&) {
    CHECK(!enable.GetValue(), "failed write restores previous limiter state");
  }
  CHECK(gst_pylon_preferred_framerate(map, false, settings) == 60,
        "disabled rate control prefers the resulting frame rate");
  CHECK(gst_pylon_configure_framerate(map, false, settings, 60, 1, nullptr),
        "resulting rate accepted");
  CHECK(!enable.GetValue(), "caps preserve an explicit disable");
  CHECK(!gst_pylon_configure_framerate(map, false, settings, 20, 1, &error),
        "inactive acquisition register cannot satisfy fixed caps");
  CHECK(g_error_matches(error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION) &&
            strstr(error->message, "60 fps"),
        "negotiation error reports the effective rate");
  g_clear_error(&error);
  Pylon::CEnumParameter trigger(map, "TriggerMode");
  trigger.SetValue("On");
  CHECK(gst_pylon_configure_framerate(map, false, {}, 60, 1, nullptr),
        "external trigger accepts nominal 60 fps");
  CHECK(!enable.GetValue() &&
            Pylon::CFloatParameter(map, "AcquisitionFrameRateAbs").GetValue() ==
                20,
        "nominal caps leave the limiter off and its register untouched");
  enable.SetValue(true);
  CHECK(gst_pylon_configure_framerate(map, false, {}, 60, 1, nullptr) &&
            enable.GetValue() &&
            Pylon::CFloatParameter(map, "AcquisitionFrameRateAbs").GetValue() ==
                20,
        "caps preserve a limiter already enabled on the camera");
  enable.SetValue(false);
  CHECK(gst_pylon_configure_framerate(map, false, settings, 30, 1, nullptr),
        "triggered stream accepts nominal rate");
  CHECK(!enable.GetValue() &&
            Pylon::CFloatParameter(map, "AcquisitionFrameRateAbs").GetValue() ==
                20,
        "triggered capture preserves rate settings with nominal 30 fps caps");

  GstPylonCache cache("SyntheticUserSet");
  GstPylonObjectSchema schema{"SyntheticUserSet", "SyntheticUserSet", &cache,
                              &map};
  GObject* child = gst_pylon_object_new_for_schema(nullptr, schema, false);
  settings = {GstPylonRateSource::Pfs, GstPylonRateSource::Pfs};
  gst_pylon_object_set_rate_settings(child, settings);
  CHECK(gst_pylon_object_execute_command(child, "UserSetLoad", &error),
        "user-set command completes");
  g_clear_error(&error);
  auto reset = gst_pylon_object_get_rate_settings(child);
  CHECK(reset.rate == GstPylonRateSource::Default &&
            reset.enable == GstPylonRateSource::Default,
        "user-set load releases ownership of rate and enable");
  g_object_unref(child);
}

static const char* kChunkAndLimitXml =
    R"XML(<?xml version="1.0" encoding="utf-8"?>
<RegisterDescription ModelName="SyntheticProbeCam" VendorName="Basler"
  StandardNameSpace="None" SchemaMajorVersion="1" SchemaMinorVersion="1"
  SchemaSubMinorVersion="0" MajorVersion="1" MinorVersion="0" SubMinorVersion="0"
  ToolTip="Synthetic chunk and limit probe nodemap"
  ProductGuid="00000000-0000-0000-0000-000000000010"
  VersionGuid="00000000-0000-0000-0000-000000000011"
  xmlns="http://www.genicam.org/GenApi/Version_1_1">

  <Category Name="Root">
    <pFeature>ChunkInt</pFeature>
    <pFeature>ChunkFloat</pFeature>
    <pFeature>ChunkBool</pFeature>
    <pFeature>ChunkEnum</pFeature>
    <pFeature>ChunkSelector</pFeature>
    <pFeature>ChunkSelectedInt</pFeature>
    <pFeature>ChunkCmd</pFeature>
    <pFeature>ModeEnum</pFeature>
    <pFeature>BoostBool</pFeature>
    <pFeature>ProbedInt</pFeature>
    <pFeature>ProbedFloat</pFeature>
  </Category>

  <Integer Name="ChunkInt">
    <Value>12345</Value>
    <Min>0</Min>
    <Max>100000</Max>
  </Integer>

  <Float Name="ChunkFloat">
    <Value>3.5</Value>
    <Min>0.0</Min>
    <Max>100.0</Max>
  </Float>

  <Boolean Name="ChunkBool">
    <pValue>ChunkBoolReg</pValue>
  </Boolean>
  <Integer Name="ChunkBoolReg"><Value>1</Value><Min>0</Min><Max>1</Max></Integer>

  <Enumeration Name="ChunkEnum">
    <EnumEntry Name="EntryA"><Value>0</Value></EnumEntry>
    <EnumEntry Name="EntryB"><Value>1</Value></EnumEntry>
    <pValue>ChunkEnumReg</pValue>
  </Enumeration>
  <Integer Name="ChunkEnumReg"><Value>1</Value><Min>0</Min><Max>1</Max></Integer>

  <Enumeration Name="ChunkSelector">
    <EnumEntry Name="GainAll"><Value>0</Value></EnumEntry>
    <EnumEntry Name="GainRed"><Value>1</Value></EnumEntry>
    <pValue>ChunkSelectorReg</pValue>
    <pSelected>ChunkSelectedInt</pSelected>
  </Enumeration>
  <Integer Name="ChunkSelectorReg"><Value>0</Value><Min>0</Min><Max>1</Max></Integer>

  <Integer Name="ChunkSelectedInt">
    <Value>77</Value>
    <Min>0</Min>
    <Max>100</Max>
  </Integer>

  <Command Name="ChunkCmd">
    <pValue>ChunkCmdReg</pValue>
    <CommandValue>1</CommandValue>
  </Command>
  <Integer Name="ChunkCmdReg"><Value>0</Value></Integer>

  <Enumeration Name="ModeEnum">
    <EnumEntry Name="Low"><Value>0</Value></EnumEntry>
    <EnumEntry Name="High"><Value>1</Value></EnumEntry>
    <pValue>ModeEnumReg</pValue>
  </Enumeration>
  <Integer Name="ModeEnumReg"><Value>0</Value><Min>0</Min><Max>1</Max></Integer>

  <Boolean Name="BoostBool">
    <pValue>BoostBoolReg</pValue>
  </Boolean>
  <Integer Name="BoostBoolReg"><Value>0</Value><Min>0</Min><Max>1</Max></Integer>

  <IntSwissKnife Name="ProbedIntMin">
    <pVariable Name="M">ModeEnumReg</pVariable>
    <Formula>(M = 0) ? 10 : 50</Formula>
  </IntSwissKnife>

  <IntSwissKnife Name="ProbedIntMax">
    <pVariable Name="M">ModeEnumReg</pVariable>
    <pVariable Name="B">BoostBoolReg</pVariable>
    <Formula>(M = 0) ? ((B = 0) ? 100 : 200) : ((B = 0) ? 300 : 400)</Formula>
  </IntSwissKnife>

  <Integer Name="ProbedInt">
    <Value>60</Value>
    <pMin>ProbedIntMin</pMin>
    <pMax>ProbedIntMax</pMax>
  </Integer>

  <SwissKnife Name="ProbedFloatMin">
    <pVariable Name="M">ModeEnumReg</pVariable>
    <Formula>(M = 0) ? 1.5 : 5.0</Formula>
  </SwissKnife>

  <SwissKnife Name="ProbedFloatMax">
    <pVariable Name="M">ModeEnumReg</pVariable>
    <pVariable Name="B">BoostBoolReg</pVariable>
    <Formula>(M = 0) ? 10.0 : ((B = 0) ? 20.0 : 50.5)</Formula>
  </SwissKnife>

  <Float Name="ProbedFloat">
    <Value>6.0</Value>
    <pMin>ProbedFloatMin</pMin>
    <pMax>ProbedFloatMax</pMax>
  </Float>
</RegisterDescription>
)XML";

static void TestChunkExtraction() {
  GenApi::CNodeMapRef map;
  map._LoadXMLFromString(kChunkAndLimitXml);

  GstStructure* st = gst_structure_new_empty("meta/x-pylon");
  gst_pylon_meta_fill_chunks_from_nodemap(st, *map._Ptr);

  gint64 iv = 0;
  gdouble dv = 0.0;
  gboolean bv = FALSE;
  const gchar* sv = nullptr;

  CHECK(gst_structure_get_int64(st, "ChunkInt", &iv) && iv == 12345,
        "chunk extraction reads integer node");
  CHECK(gst_structure_get_double(st, "ChunkFloat", &dv) && dv == 3.5,
        "chunk extraction reads float node");
  CHECK(gst_structure_get_boolean(st, "ChunkBool", &bv) && bv == TRUE,
        "chunk extraction reads boolean node");
  sv = gst_structure_get_string(st, "ChunkEnum");
  CHECK(sv != nullptr && std::strcmp(sv, "EntryB") == 0,
        "chunk extraction reads enumeration node");
  CHECK(
      gst_structure_get_int64(st, "ChunkSelectedInt-GainAll", &iv) && iv == 77,
      "chunk extraction reads selector-indexed GainAll");
  CHECK(
      gst_structure_get_int64(st, "ChunkSelectedInt-GainRed", &iv) && iv == 77,
      "chunk extraction reads selector-indexed GainRed");
  CHECK(!gst_structure_has_field(st, "ChunkCmd"),
        "chunk extraction skips unsupported command node");

  gst_structure_free(st);
}

static void TestLimitProbe() {
  GenApi::CNodeMapRef map;
  map._LoadXMLFromString(kChunkAndLimitXml);

  gchar* tmp_cache = g_dir_make_tmp("gstpylon-probe-test-XXXXXX", nullptr);
  CHECK(tmp_cache != nullptr, "created temp cache dir for limit probe");
  g_setenv("XDG_CACHE_HOME", tmp_cache, TRUE);
  g_setenv("GST_PYLON_PROBE_LIMITS", "1", TRUE);

  GstPylonCache cache("SyntheticLimitProbe");
  GstPylonObjectSchema schema{"SyntheticLimitProbe", "SyntheticLimitProbe",
                              &cache, map._Ptr};
  GObject* obj = gst_pylon_object_new_for_schema(nullptr, schema, false);
  CHECK(obj != nullptr, "introspected SyntheticLimitProbe with PROBE_LIMITS=1");

  GParamSpec* int_pspec =
      g_object_class_find_property(G_OBJECT_GET_CLASS(obj), "ProbedInt");
  CHECK(int_pspec != nullptr && G_IS_PARAM_SPEC_INT64(int_pspec),
        "ProbedInt property registered as int64");
  if (int_pspec && G_IS_PARAM_SPEC_INT64(int_pspec)) {
    auto* p = G_PARAM_SPEC_INT64(int_pspec);
    CHECK(p->minimum == 10 && p->maximum == 100,
          "integer limit probe resolves computed SwissKnife bounds [10, 100]");
  }

  GParamSpec* flt_pspec =
      g_object_class_find_property(G_OBJECT_GET_CLASS(obj), "ProbedFloat");
  CHECK(flt_pspec != nullptr && G_IS_PARAM_SPEC_DOUBLE(flt_pspec),
        "ProbedFloat property registered as double");
  if (flt_pspec && G_IS_PARAM_SPEC_DOUBLE(flt_pspec)) {
    auto* p = G_PARAM_SPEC_DOUBLE(flt_pspec);
    CHECK(p->minimum == 1.5 && p->maximum == 10.0,
          "double limit probe resolves computed SwissKnife bounds [1.5, 10.0]");
  }

  /* Original invalidator values must be restored after probing */
  Pylon::CEnumParameter mode(*map._Ptr, "ModeEnum");
  Pylon::CBooleanParameter boost(*map._Ptr, "BoostBool");
  CHECK(mode.GetValue() == "Low" && !boost.GetValue(),
        "limit probe restores original invalidator settings");

  g_object_unref(obj);
  g_unsetenv("GST_PYLON_PROBE_LIMITS");
  g_free(tmp_cache);
}

int main(int argc, char** argv) {
  gst_init(&argc, &argv);

  try {
    TestLegacyFramerate();
    TestLoadAndValidSelector();
    TestUnknownSelectorThrowsCleanly();
    TestSecondChildWritableScan();
    TestWideIntegerSelectorRegistration();
    TestChunkExtraction();
    TestLimitProbe();
  } catch (const GenICam::GenericException& e) {
    std::fprintf(stderr, "Uncaught GenICam exception: %s\n",
                 e.GetDescription());
    return EXIT_FAILURE;
  }

  if (failures > 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return EXIT_FAILURE;
  }
  std::printf("All synthetic nodemap tests passed\n");
  return EXIT_SUCCESS;
}
