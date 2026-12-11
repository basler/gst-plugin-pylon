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

#include "gstpylondebug.h"
#include "gstpylonfeaturewalker.h"
#include "gstpylonobject.h"
#include "gstpylonparamspecs.h"
#include "gstpylonratewrite.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

typedef struct {
  gint width;
  gint height;
  gint offsetx;
  gint offsety;
} dimension_t;

struct PylonObjectImpl {
  std::shared_ptr<Pylon::CBaslerUniversalInstantCamera> camera;
  std::shared_ptr<std::recursive_mutex> camera_mutex;
  GenApi::INodeMap* nodemap = nullptr;
  gboolean enable_correction = FALSE;
  GstPylonRateSettings rate_settings{};
  dimension_t dimension_cache{-1, -1, -1, -1};
  GstPylonFramerateChangedCb framerate_changed_cb = nullptr;
  gpointer framerate_changed_data = nullptr;

  PylonObjectImpl() noexcept = default;
};

static_assert(std::is_nothrow_default_constructible_v<PylonObjectImpl>,
              "PylonObjectImpl must be nothrow default constructible for "
              "placement-new in gst_pylon_object_init");
static_assert(std::is_nothrow_destructible_v<PylonObjectImpl>,
              "PylonObjectImpl must be nothrow destructible for "
              "gst_pylon_object_finalize");

typedef struct _GstPylonObjectPrivate {
  alignas(PylonObjectImpl) unsigned char impl_storage[sizeof(PylonObjectImpl)];
} GstPylonObjectPrivate;

namespace {

class OptionalCameraLock {
 public:
  explicit OptionalCameraLock(
      const std::shared_ptr<std::recursive_mutex>& mutex)
      : mutex_(mutex) {
    if (mutex_) {
      mutex_->lock();
    }
  }
  ~OptionalCameraLock() {
    if (mutex_) {
      mutex_->unlock();
    }
  }
  OptionalCameraLock(const OptionalCameraLock&) = delete;
  OptionalCameraLock& operator=(const OptionalCameraLock&) = delete;

 private:
  std::shared_ptr<std::recursive_mutex> mutex_;
};

class PylonFeatureName {
 public:
  explicit PylonFeatureName(const gchar* gst_name) {
    if (!gst_name) {
      cstr_ = "";
      return;
    }
    const std::string_view name(gst_name);
    if (name.find('-') == std::string_view::npos) {
      cstr_ = gst_name;
      return;
    }
    if (name.size() < stack_buf_.size()) {
      for (size_t i = 0; i < name.size(); ++i) {
        stack_buf_[i] = (name[i] == '-') ? '_' : name[i];
      }
      stack_buf_[name.size()] = '\0';
      cstr_ = stack_buf_.data();
    } else {
      heap_buf_.assign(name.data(), name.size());
      std::replace(heap_buf_.begin(), heap_buf_.end(), '-', '_');
      cstr_ = heap_buf_.c_str();
    }
  }

  const gchar* c_str() const noexcept { return cstr_; }

 private:
  std::array<char, 128> stack_buf_;
  std::string heap_buf_;
  const gchar* cstr_;
};

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
std::atomic<bool> g_test_inject_std_exception{false};
#endif

}  // namespace

/************************************************************
 * Start of GObject definition
 ***********************************************************/

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(GstPylonObject, gst_pylon_object,
                                    GST_TYPE_OBJECT)

static inline PylonObjectImpl* gst_pylon_object_impl(
    GstPylonObject* self) noexcept {
  auto* priv = static_cast<GstPylonObjectPrivate*>(
      gst_pylon_object_get_instance_private(self));
  return std::launder(reinterpret_cast<PylonObjectImpl*>(priv->impl_storage));
}

static std::string gst_pylon_object_get_schema_type_name(
    const GstPylonObjectSchema& schema);
static GType gst_pylon_object_find_schema_type(
    const GstPylonObjectSchema& schema);
static GType gst_pylon_object_ensure_schema_type(
    const GstPylonObjectSchema& schema);
static void gst_pylon_object_install_properties(
    GstPylonObjectClass* klass, const GstPylonObjectSchema& schema);
static void gst_pylon_object_set_property(GObject* object, guint property_id,
                                          const GValue* value,
                                          GParamSpec* pspec);
static void gst_pylon_object_get_property(GObject* object, guint property_id,
                                          GValue* value, GParamSpec* pspec);
static std::mutex schema_type_registry_mutex;

static void gst_pylon_object_schema_class_init(gpointer klass,
                                               gpointer class_data) {
  GObjectClass* oclass = G_OBJECT_CLASS(klass);
  /* GObject clears set_property/get_property on every derived class before
   * class_init so subclasses that install properties must wire them explicitly.
   */
  oclass->set_property = gst_pylon_object_set_property;
  oclass->get_property = gst_pylon_object_get_property;

  auto* schema = static_cast<GstPylonObjectSchema*>(class_data);
  gst_pylon_object_install_properties(GST_PYLON_OBJECT_CLASS(klass), *schema);
  delete schema;
}

GType gst_pylon_object_register_schema(const GstPylonObjectSchema& schema) {
  return gst_pylon_object_ensure_schema_type(schema);
}

static GType gst_pylon_object_find_schema_type(
    const GstPylonObjectSchema& schema) {
  std::string type_name = gst_pylon_object_get_schema_type_name(schema);
  return g_type_from_name(type_name.c_str());
}

static GType gst_pylon_object_ensure_schema_type(
    const GstPylonObjectSchema& schema) {
  std::lock_guard<std::mutex> lock(schema_type_registry_mutex);

  GType type = gst_pylon_object_find_schema_type(schema);
  if (type) {
    return type;
  }

  auto* class_data = new GstPylonObjectSchema(schema);
  std::string type_name = gst_pylon_object_get_schema_type_name(schema);

  GTypeInfo typeinfo = {
      sizeof(GstPylonObjectClass),
      NULL,
      NULL,
      gst_pylon_object_schema_class_init,
      NULL,
      class_data,
      sizeof(GstPylonObject),
      0,
      NULL,
      NULL,
  };

  type = g_type_register_static(GST_TYPE_PYLON_OBJECT, type_name.c_str(),
                                &typeinfo, static_cast<GTypeFlags>(0));

  return type;
}

/************************************************************
 * End of GObject definition
 ***********************************************************/

/* prototypes */

static std::string gst_pylon_object_get_schema_type_name(
    const GstPylonObjectSchema& schema) {
  gchar* schema_hash = g_compute_checksum_for_string(
      G_CHECKSUM_SHA256, schema.schema_cache_key.c_str(),
      schema.schema_cache_key.size());
  std::string type_name = gst_pylon_param_spec_sanitize_name(
      (schema.device_full_name + "_" + schema_hash).c_str());
  g_free(schema_hash);
  return type_name;
}

/* Set a pylon feature from a gstreamer gst property */
template <typename F, typename P>
static void gst_pylon_object_set_pylon_feature(PylonObjectImpl* priv,
                                               F get_value, const GValue* value,
                                               const gchar* name);

template <typename F, typename P>
static void gst_pylon_object_set_pylon_selected_feature(
    GenApi::INodeMap& nodemap, F get_value, const GValue* value,
    const gchar* feature, const gchar* selector, guint64& selector_value);

template <typename T, typename P>
static T gst_pylon_object_get_pylon_property(GenApi::INodeMap& nodemap,
                                             const gchar* name);

template <typename F, typename P>
static void gst_pylon_object_feature_set_value(
    GParamSpec* pspec, PylonObjectImpl* priv,
    GstPylonParamSpecSelectorData* selector_data, F get_value,
    const GValue* value);

template <typename F, typename P>
static void gst_pylon_object_feature_get_value(
    GParamSpec* pspec, PylonObjectImpl* priv,
    GstPylonParamSpecSelectorData* selector_data, F set_value, GValue* value);

static void gst_pylon_object_finalize(GObject* self);

/* GValue get fptr */
typedef gint64 (*GGetInt64)(const GValue*);
typedef gboolean (*GGetBool)(const GValue*);
typedef gdouble (*GGetDouble)(const GValue*);
typedef const gchar* (*GGetString)(const GValue*);
typedef gint (*GGetEnum)(const GValue*);

/* GValue set fptr */
typedef void (*GSetInt64)(GValue*, gint64);
typedef void (*GSetBool)(GValue*, gboolean);
typedef void (*GSetDouble)(GValue*, gdouble);
typedef void (*GSetString)(GValue*, const gchar*);
typedef void (*GSetEnum)(GValue*, gint);

/* implementations */

static void gst_pylon_object_install_properties(
    GstPylonObjectClass* klass, const GstPylonObjectSchema& schema) {
  g_return_if_fail(klass);

  GObjectClass* oclass = G_OBJECT_CLASS(klass);

  GstPylonFeatureWalker::install_properties(oclass, schema);
}

static void gst_pylon_object_class_init(GstPylonObjectClass* klass) {
  GObjectClass* oclass = G_OBJECT_CLASS(klass);

  oclass->finalize = gst_pylon_object_finalize;
}

static void gst_pylon_object_init(GstPylonObject* self) {
  auto* priv = static_cast<GstPylonObjectPrivate*>(
      gst_pylon_object_get_instance_private(self));
  auto* impl = new (priv->impl_storage) PylonObjectImpl();
  (void)impl;
}

/* Set pylon feature from gst property */
template <class F, typename P>
static void gst_pylon_object_set_pylon_feature(PylonObjectImpl* priv,
                                               F get_value, const GValue* value,
                                               const gchar* name) {
  P param(*priv->nodemap, name);
  param.SetValue(get_value(value));
  GST_INFO("Set Feature %s: %s", name, param.ToString().c_str());
}

template <>
void gst_pylon_object_set_pylon_feature<GGetInt64, Pylon::CIntegerParameter>(
    PylonObjectImpl* priv, GGetInt64 get_value, const GValue* value,
    const gchar* name) {
  Pylon::CIntegerParameter param(*priv->nodemap, name);
  int64_t gst_val = get_value(value);
  bool value_corrected = false;

  if (priv->enable_correction) {
    /* the rules to check an integer are complex.
     * leave decision to correct the value to genicam
     */
    try {
      param.SetValue(gst_val);
    } catch (const GenICam::OutOfRangeException&) {
      value_corrected = true;
      param.SetValue(
          gst_val,
          Pylon::EIntegerValueCorrection::IntegerValueCorrection_Nearest);
    }
  } else {
    param.SetValue(get_value(value));
  }
  GST_INFO("Set Feature %s: %s%s", name, param.ToString().c_str(),
           value_corrected ? " [corrected]" : "");
}

template <>
void gst_pylon_object_set_pylon_feature<GGetDouble, Pylon::CFloatParameter>(
    PylonObjectImpl* priv, GGetDouble get_value, const GValue* value,
    const gchar* name) {
  Pylon::CFloatParameter param(*priv->nodemap, name);
  double gst_val = get_value(value);
  bool value_corrected = false;
  auto write = [&] {
    if (priv->enable_correction &&
        (gst_val > param.GetMax() || gst_val < param.GetMin())) {
      value_corrected = true;
      param.SetValue(
          gst_val,
          Pylon::EFloatValueCorrection::FloatValueCorrection_ClipToRange);
    } else {
      param.SetValue(gst_val);
    }
  };
  const bool explicit_rate = gst_pylon_is_rate_feature(name);
  if (explicit_rate) {
    gst_pylon_write_explicit_rate(*priv->nodemap, write);
    priv->rate_settings.enable = GstPylonRateSource::Child;
  } else {
    write();
  }

  GST_INFO("Set Feature %s: %s%s", name, param.ToString().c_str(),
           value_corrected ? " [corrected]" : "");
  if (explicit_rate) {
    priv->rate_settings.rate = GstPylonRateSource::Child;
    if (priv->framerate_changed_cb) {
      priv->framerate_changed_cb(priv->framerate_changed_data,
                                 param.GetValue());
    }
  }
}

template <>
void gst_pylon_object_set_pylon_feature<GGetEnum, Pylon::CEnumParameter>(
    PylonObjectImpl* priv, GGetEnum get_value, const GValue* value,
    const gchar* name) {
  Pylon::CEnumParameter param(*priv->nodemap, name);
  param.SetIntValue(get_value(value));
  GST_INFO("Set Feature %s: %s", name, param.ToString().c_str());
}

/* Get gst property from pylon feature */
template <class F, typename P>
static void gst_pylon_object_get_pylon_feature(GenApi::INodeMap& nodemap,
                                               F set_value, GValue* value,
                                               const gchar* name) {
  P param(nodemap, name);
  set_value(value, param.GetValue());
  GST_DEBUG("Get Feature %s: %s", name, param.ToString().c_str());
}

template <>
void gst_pylon_object_get_pylon_feature<GSetEnum, Pylon::CEnumParameter>(
    GenApi::INodeMap& nodemap, GSetEnum set_value, GValue* value,
    const gchar* name) {
  Pylon::CEnumParameter param(nodemap, name);
  set_value(value, param.GetIntValue());
  GST_DEBUG("Get Feature %s: %s", name, param.ToString().c_str());
}

template <>
void gst_pylon_object_get_pylon_feature<GSetString, Pylon::CStringParameter>(
    GenApi::INodeMap& nodemap, GSetString set_value, GValue* value,
    const gchar* name) {
  Pylon::CStringParameter param(nodemap, name);
  set_value(value, param.GetValue().c_str());
  GST_DEBUG("Get Feature %s: %s", name, param.ToString().c_str());
}

void gst_pylon_object_set_pylon_selector(GenApi::INodeMap& nodemap,
                                         const gchar* selector_name,
                                         gint64& selector_value) {
  if (!selector_name || selector_name[0] == '\0') {
    throw Pylon::GenericException("Selector name is empty", __FILE__, __LINE__);
  }
  GenApi::INode* node = nodemap.GetNode(selector_name);
  if (!node) {
    std::string msg =
        "Unknown selector node \"" + std::string(selector_name) + "\"";
    throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
  }
  gint selector_type = node->GetPrincipalInterfaceType();
  switch (selector_type) {
    case GenApi::intfIEnumeration:
      Pylon::CEnumParameter(nodemap, selector_name).SetIntValue(selector_value);
      GST_INFO(
          "Set Selector-Feature %s: %s", selector_name,
          Pylon::CEnumParameter(nodemap, selector_name).ToString().c_str());
      break;
    case GenApi::intfIInteger:
      Pylon::CIntegerParameter(nodemap, selector_name).SetValue(selector_value);
      GST_INFO(
          "Set Selector-Feature %s: %s", selector_name,
          Pylon::CIntegerParameter(nodemap, selector_name).ToString().c_str());
      break;
    default:
      std::string error_msg = "Selector \"" + std::string(selector_name) +
                              "\"" + " is of invalid type " +
                              std::to_string(selector_type);
      throw Pylon::GenericException(error_msg.c_str(), __FILE__, __LINE__);
  }
}

template <typename T, typename P>
static T gst_pylon_object_get_pylon_property(GenApi::INodeMap& nodemap,
                                             const gchar* name) {
  P param(nodemap, name);
  T val = param.GetValue();
  GST_DEBUG("Get Feature %s: %s", name, param.ToString().c_str());
  return val;
}

template <typename F, typename P>
static void gst_pylon_object_feature_set_value(
    GParamSpec* pspec, PylonObjectImpl* priv,
    GstPylonParamSpecSelectorData* selector_data, F get_value,
    const GValue* value) {
  /* The value accepted by the pspec can be a direct feature or a feature that
   * has a selector. */

  if (GST_PYLON_PARAM_FLAG_IS_SET(pspec, GST_PYLON_PARAM_IS_SELECTOR)) {
    gst_pylon_object_set_pylon_selector(*priv->nodemap, selector_data->selector,
                                        selector_data->selector_value);
    gst_pylon_object_set_pylon_feature<F, P>(priv, get_value, value,
                                             selector_data->feature);
  } else {
    /* Decanonicalize gst to pylon name */
    const PylonFeatureName name_pylon(pspec->name);
    gst_pylon_object_set_pylon_feature<F, P>(priv, get_value, value,
                                             name_pylon.c_str());
  }
}

template <typename F, typename P>
static void gst_pylon_object_feature_get_value(
    GParamSpec* pspec, PylonObjectImpl* priv,
    GstPylonParamSpecSelectorData* selector_data, F set_value, GValue* value) {
  /* The value accepted by the pspec can be a direct feature or a feature that
   * has a selector. */
  if (GST_PYLON_PARAM_FLAG_IS_SET(pspec, GST_PYLON_PARAM_IS_SELECTOR)) {
    gst_pylon_object_set_pylon_selector(*priv->nodemap, selector_data->selector,
                                        selector_data->selector_value);
    gst_pylon_object_get_pylon_feature<F, P>(*priv->nodemap, set_value, value,
                                             selector_data->feature);
  } else {
    /* Decanonicalize gst to pylon name */
    const PylonFeatureName name_pylon(pspec->name);
    gst_pylon_object_get_pylon_feature<F, P>(*priv->nodemap, set_value, value,
                                             name_pylon.c_str());
  }
}

static void gst_pylon_object_set_property(GObject* object, guint property_id,
                                          const GValue* value,
                                          GParamSpec* pspec) {
  (void)property_id;
  GstPylonObject* self = GST_PYLON_OBJECT(object);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  GType value_type = g_type_fundamental(G_VALUE_TYPE(value));
  GstPylonParamSpecSelectorData* selector_data = NULL;
  const std::string_view prop_name = pspec->name ? pspec->name : "";

  if (GST_PYLON_PARAM_FLAG_IS_SET(pspec, GST_PYLON_PARAM_IS_SELECTOR)) {
    selector_data = gst_pylon_param_spec_selector_get_data(pspec);
  }

  /* check if property is from dimension list
   * and set before streaming
   */
  if (priv->camera && !priv->camera->IsGrabbing()) {
    bool is_cached = false;
    if (prop_name == "OffsetX") {
      priv->dimension_cache.offsetx = g_value_get_int64(value);
      is_cached = true;
    } else if (prop_name == "OffsetY") {
      priv->dimension_cache.offsety = g_value_get_int64(value);
      is_cached = true;
    } else if (prop_name == "Width") {
      priv->dimension_cache.width = g_value_get_int64(value);
      is_cached = true;
    } else if (prop_name == "Height") {
      priv->dimension_cache.height = g_value_get_int64(value);
      is_cached = true;
    }
    if (is_cached) {
      GST_INFO("Caching property \"%s\". Value is checked during caps fixation",
               pspec->name);

      /* skip to set the camera property value
       * any value in the gst property range of this feature is accepted in this
       * phase
       */
      return;
    }
  }

  try {
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
    if (g_test_inject_std_exception.load(std::memory_order_relaxed)) {
      throw std::bad_alloc();
    }
#endif
    if (!priv->nodemap) {
      throw Pylon::GenericException("Camera nodemap is not bound", __FILE__,
                                    __LINE__);
    }
    switch (value_type) {
      case G_TYPE_INT64:
        gst_pylon_object_feature_set_value<GGetInt64, Pylon::CIntegerParameter>(
            pspec, priv, selector_data, g_value_get_int64, value);
        break;
      case G_TYPE_BOOLEAN:
        gst_pylon_object_feature_set_value<GGetBool, Pylon::CBooleanParameter>(
            pspec, priv, selector_data, g_value_get_boolean, value);
        if (prop_name == "AcquisitionFrameRateEnable") {
          priv->rate_settings.enable = GstPylonRateSource::Child;
          if (priv->framerate_changed_cb)
            priv->framerate_changed_cb(priv->framerate_changed_data, 0);
        }
        break;
      case G_TYPE_DOUBLE:
        gst_pylon_object_feature_set_value<GGetDouble, Pylon::CFloatParameter>(
            pspec, priv, selector_data, g_value_get_double, value);
        break;
      case G_TYPE_STRING:
        gst_pylon_object_feature_set_value<GGetString, Pylon::CStringParameter>(
            pspec, priv, selector_data, g_value_get_string, value);
        break;
      case G_TYPE_ENUM:
        gst_pylon_object_feature_set_value<GGetEnum, Pylon::CEnumParameter>(
            pspec, priv, selector_data, g_value_get_enum, value);
        break;

      default: {
        std::string msg =
            "Unsupported GType: " + std::string(g_type_name(pspec->value_type));
        throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
      }
    }
  } catch (const Pylon::GenericException& e) {
    GstObject* parent = GST_OBJECT_PARENT(object);
    if (parent && GST_IS_ELEMENT(parent)) {
      GST_ELEMENT_ERROR(
          GST_ELEMENT(parent), LIBRARY, SETTINGS,
          ("Failed to set camera feature \"%s\".", pspec->name),
          ("Device \"%s\": %s",
           priv->camera
               ? priv->camera->GetDeviceInfo().GetFriendlyName().c_str()
               : "(unknown)",
           e.GetDescription()));
    } else {
      GST_ERROR(
          "Unable to set pylon property \"%s\" on \"%s\": %s", pspec->name,
          priv->camera ? priv->camera->GetDeviceInfo().GetFriendlyName().c_str()
                       : "(unknown)",
          e.GetDescription());
    }
  } catch (const std::exception& e) {
    GstObject* parent = GST_OBJECT_PARENT(object);
    if (parent && GST_IS_ELEMENT(parent)) {
      GST_ELEMENT_ERROR(
          GST_ELEMENT(parent), LIBRARY, SETTINGS,
          ("Failed to set camera feature \"%s\".", pspec->name),
          ("Device \"%s\": %s",
           priv->camera
               ? priv->camera->GetDeviceInfo().GetFriendlyName().c_str()
               : "(unknown)",
           e.what()));
    } else {
      GST_ERROR(
          "Unable to set pylon property \"%s\" on \"%s\": %s", pspec->name,
          priv->camera ? priv->camera->GetDeviceInfo().GetFriendlyName().c_str()
                       : "(unknown)",
          e.what());
    }
  }
}

static void gst_pylon_object_get_property(GObject* object, guint property_id,
                                          GValue* value, GParamSpec* pspec) {
  (void)property_id;
  GstPylonObject* self = GST_PYLON_OBJECT(object);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  GstPylonParamSpecSelectorData* selector_data = NULL;

  if (GST_PYLON_PARAM_FLAG_IS_SET(pspec, GST_PYLON_PARAM_IS_SELECTOR)) {
    selector_data = gst_pylon_param_spec_selector_get_data(pspec);
  }

  /* check if property is from dimension list
   * and get from cache if not streaming
   */
  if (priv->camera && !priv->camera->IsGrabbing()) {
    const std::string_view prop_name = pspec->name ? pspec->name : "";
    bool is_cached = false;
    if (prop_name == "OffsetX" && priv->dimension_cache.offsetx >= 0) {
      is_cached = true;
      g_value_set_int64(value, priv->dimension_cache.offsetx);
    } else if (prop_name == "OffsetY" && priv->dimension_cache.offsety >= 0) {
      is_cached = true;
      g_value_set_int64(value, priv->dimension_cache.offsety);
    } else if (prop_name == "Width" && priv->dimension_cache.width >= 0) {
      is_cached = true;
      g_value_set_int64(value, priv->dimension_cache.width);
    } else if (prop_name == "Height" && priv->dimension_cache.height >= 0) {
      is_cached = true;
      g_value_set_int64(value, priv->dimension_cache.height);
    }

    if (is_cached) {
      GST_INFO(
          "Read cached property \"%s\". Value might be adjusted during caps "
          "fixation",
          pspec->name);

      return;
    }
  }

  try {
    if (!priv->nodemap) {
      throw Pylon::GenericException("Camera nodemap is not bound", __FILE__,
                                    __LINE__);
    }
    switch (g_type_fundamental(pspec->value_type)) {
      case G_TYPE_INT64:
        gst_pylon_object_feature_get_value<GSetInt64, Pylon::CIntegerParameter>(
            pspec, priv, selector_data, g_value_set_int64, value);
        break;
      case G_TYPE_BOOLEAN:
        gst_pylon_object_feature_get_value<GSetBool, Pylon::CBooleanParameter>(
            pspec, priv, selector_data, g_value_set_boolean, value);
        break;
      case G_TYPE_DOUBLE:
        gst_pylon_object_feature_get_value<GSetDouble, Pylon::CFloatParameter>(
            pspec, priv, selector_data, g_value_set_double, value);
        break;
      case G_TYPE_STRING:
        gst_pylon_object_feature_get_value<GSetString, Pylon::CStringParameter>(
            pspec, priv, selector_data, g_value_set_string, value);
        break;
      case G_TYPE_ENUM:
        gst_pylon_object_feature_get_value<GSetEnum, Pylon::CEnumParameter>(
            pspec, priv, selector_data, g_value_set_enum, value);
        break;
      default: {
        std::string msg =
            "Unsupported GType: " + std::string(g_type_name(pspec->value_type));
        throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
      }
    }
  } catch (const Pylon::GenericException& e) {
    GST_ERROR("Unable to get pylon property \"%s\" on \"%s\": %s", pspec->name,
              priv->camera
                  ? priv->camera->GetDeviceInfo().GetFriendlyName().c_str()
                  : "(unknown)",
              e.GetDescription());
  } catch (const std::exception& e) {
    GST_ERROR("Unable to get pylon property \"%s\" on \"%s\": %s", pspec->name,
              priv->camera
                  ? priv->camera->GetDeviceInfo().GetFriendlyName().c_str()
                  : "(unknown)",
              e.what());
  }
}

GObject* gst_pylon_object_new_for_schema(
    std::shared_ptr<Pylon::CBaslerUniversalInstantCamera> camera,
    const GstPylonObjectSchema& schema, gboolean enable_correction,
    std::shared_ptr<std::recursive_mutex> camera_mutex) {
  std::string type_name = gst_pylon_object_get_schema_type_name(schema);
  GType type = gst_pylon_object_ensure_schema_type(schema);

  GObject* obj = G_OBJECT(g_object_new(type, "name", type_name.c_str(), NULL));
  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);

  priv->camera = std::move(camera);
  priv->camera_mutex = std::move(camera_mutex);
  priv->nodemap = &schema.node_map();
  priv->enable_correction = enable_correction;
  priv->rate_settings = {};
  priv->framerate_changed_cb = NULL;
  priv->framerate_changed_data = NULL;

  /* setup dimension cache
   * -1 -> not activly set
   */
  priv->dimension_cache = {-1, -1, -1, -1};

  return obj;
}

void gst_pylon_object_rebind_nodemap(GObject* obj, GenApi::INodeMap* nodemap) {
  g_return_if_fail(GST_IS_PYLON_OBJECT(obj));

  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  priv->nodemap = nodemap;
}

void gst_pylon_object_set_framerate_callback(GObject* obj,
                                             GstPylonFramerateChangedCb cb,
                                             gpointer user_data) {
  g_return_if_fail(GST_IS_PYLON_OBJECT(obj));

  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  priv->framerate_changed_cb = cb;
  priv->framerate_changed_data = user_data;
}

gboolean gst_pylon_object_execute_command(GObject* obj,
                                          const gchar* command_name,
                                          GError** err) {
  g_return_val_if_fail(GST_IS_PYLON_OBJECT(obj), FALSE);
  g_return_val_if_fail(command_name && command_name[0] != '\0', FALSE);
  g_return_val_if_fail(err && *err == NULL, FALSE);

  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);

  if (!priv->nodemap) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Node map not initialized for command \"%s\"", command_name);
    return FALSE;
  }

  try {
    std::string feature = command_name;
    std::string selector_val;

    /* Support "CommandName-SelectorEntry" syntax matching selector properties
     */
    const auto dash_pos = feature.find('-');
    if (dash_pos != std::string::npos) {
      selector_val = feature.substr(dash_pos + 1);
      feature = feature.substr(0, dash_pos);
    }

    GenApi::INode* node = priv->nodemap->GetNode(feature.c_str());
    if (!node) {
      g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_SETTINGS,
                  "Unknown GenICam command \"%s\"", feature.c_str());
      return FALSE;
    }

    if (node->GetPrincipalInterfaceType() != GenApi::intfICommand) {
      g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_SETTINGS,
                  "Feature \"%s\" is not a GenICam command", feature.c_str());
      return FALSE;
    }

    if (!selector_val.empty()) {
      GenApi::INode* selector_node = NULL;
      GstPylonFeatureWalker::process_selector_features(node, &selector_node);
      if (selector_node) {
        Pylon::CEnumParameter sel_param(selector_node);
        if (sel_param.CanSetValue(selector_val.c_str())) {
          sel_param.SetValue(selector_val.c_str());
        } else {
          g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_SETTINGS,
                      "Selector value \"%s\" cannot be set for command \"%s\"",
                      selector_val.c_str(), feature.c_str());
          return FALSE;
        }
      }
    }

    Pylon::CCommandParameter cmd(node);
    if (!cmd.IsWritable()) {
      g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_SETTINGS,
                  "GenICam command \"%s\" is not currently executable",
                  feature.c_str());
      return FALSE;
    }

    cmd.Execute();
    if (feature == "UserSetLoad") {
      priv->rate_settings = {};
      if (priv->framerate_changed_cb)
        priv->framerate_changed_cb(priv->framerate_changed_data, 0);
    }
    GST_INFO("Executed GenICam Command %s", command_name);
    return TRUE;
  } catch (const GenICam::GenericException& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.GetDescription());
    return FALSE;
  } catch (const std::exception& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                e.what());
    return FALSE;
  }
}

void gst_pylon_object_set_enable_correction(GObject* obj,
                                            gboolean enable_correction) {
  g_return_if_fail(GST_IS_PYLON_OBJECT(obj));

  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  priv->enable_correction = enable_correction;
}

gboolean gst_pylon_object_get_enable_correction(GObject* obj) {
  g_return_val_if_fail(GST_IS_PYLON_OBJECT(obj), FALSE);

  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  return priv->enable_correction;
}

void gst_pylon_object_get_dimension_cache(GObject* obj, gint* width,
                                          gint* height) {
  g_return_if_fail(GST_IS_PYLON_OBJECT(obj));

  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  if (width) {
    *width = priv->dimension_cache.width;
  }
  if (height) {
    *height = priv->dimension_cache.height;
  }
}

void gst_pylon_object_take_offset_cache(GObject* obj, gint* offsetx,
                                        gint* offsety) {
  g_return_if_fail(GST_IS_PYLON_OBJECT(obj));

  GstPylonObject* self = GST_PYLON_OBJECT(obj);
  PylonObjectImpl* priv = gst_pylon_object_impl(self);
  OptionalCameraLock cam_lock(priv->camera_mutex);
  if (offsetx) {
    *offsetx = priv->dimension_cache.offsetx;
    priv->dimension_cache.offsetx = -1;
  }
  if (offsety) {
    *offsety = priv->dimension_cache.offsety;
    priv->dimension_cache.offsety = -1;
  }
}

GstPylonRateSettings gst_pylon_object_get_rate_settings(GObject* obj) {
  g_return_val_if_fail(GST_IS_PYLON_OBJECT(obj), GstPylonRateSettings{});
  PylonObjectImpl* priv = gst_pylon_object_impl(GST_PYLON_OBJECT(obj));
  OptionalCameraLock lock(priv->camera_mutex);
  return priv->rate_settings;
}

void gst_pylon_object_set_rate_settings(GObject* obj,
                                        GstPylonRateSettings settings) {
  g_return_if_fail(GST_IS_PYLON_OBJECT(obj));
  PylonObjectImpl* priv = gst_pylon_object_impl(GST_PYLON_OBJECT(obj));
  OptionalCameraLock lock(priv->camera_mutex);
  priv->rate_settings = settings;
}

static void gst_pylon_object_finalize(GObject* object) {
  GstPylonObject* self = GST_PYLON_OBJECT(object);
  gst_pylon_object_impl(self)->~PylonObjectImpl();

  G_OBJECT_CLASS(gst_pylon_object_parent_class)->finalize(object);
}

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
void gst_pylon_object_test_set_inject_std_exception(gboolean enable) {
  g_test_inject_std_exception.store(enable != FALSE, std::memory_order_relaxed);
}
#endif
