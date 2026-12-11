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

#include "gstpyloncache.h"
#include "gstpyloncacheutil.h"
#include "gstpylondebug.h"

#include <gst/pylon/gstpylonincludes.h>

#include <utility>

GstPylonCache::GstPylonCache(const std::string& name,
                             gboolean enable_limit_probe)
    : filepath(gst_pylon_cache_build_filepath(name, ".config")),
      feature_cache_dict(g_key_file_new()),
      is_modified(FALSE),
      enable_limit_probe(enable_limit_probe) {
  /* load initial cache file */
  if (!LoadCacheFile()) {
    GST_LOG("No feature cache file found");
  }
}

GstPylonCache::GstPylonCache(GstPylonCache&& other) noexcept
    : filepath(std::move(other.filepath)),
      feature_cache_dict(std::exchange(other.feature_cache_dict, nullptr)),
      is_modified(std::exchange(other.is_modified, FALSE)),
      enable_limit_probe(other.enable_limit_probe) {}

GstPylonCache& GstPylonCache::operator=(GstPylonCache&& other) noexcept {
  if (this != &other) {
    if (this->feature_cache_dict) {
      g_key_file_free(this->feature_cache_dict);
    }
    filepath = std::move(other.filepath);
    feature_cache_dict = std::exchange(other.feature_cache_dict, nullptr);
    is_modified = std::exchange(other.is_modified, FALSE);
    enable_limit_probe = other.enable_limit_probe;
  }
  return *this;
}

GstPylonCache::~GstPylonCache() {
  if (this->feature_cache_dict) {
    g_key_file_free(this->feature_cache_dict);
  }
}

gboolean GstPylonCache::IsLimitProbeEnabled() const {
  const gchar* env = g_getenv("GST_PYLON_PROBE_LIMITS");
  if (env) {
    if (g_strcmp0(env, "0") == 0 || g_ascii_strcasecmp(env, "false") == 0) {
      return FALSE;
    }
    if (g_strcmp0(env, "1") == 0 || g_ascii_strcasecmp(env, "true") == 0) {
      return TRUE;
    }
  }

  return enable_limit_probe;
}

gboolean GstPylonCache::LoadCacheFile() {
  gboolean ret = TRUE;

  /* Check if file exists */
  ret = g_file_test(this->filepath.c_str(), G_FILE_TEST_EXISTS);
  if (!ret) {
    return FALSE;
  }

  /* Check if file contents are valid, this also sets the content of the
   * GKeyFile object if valid */
  ret = g_key_file_load_from_file(
      this->feature_cache_dict, this->filepath.c_str(), G_KEY_FILE_NONE, NULL);
  if (!ret) {
    return FALSE;
  }
  return TRUE;
}

gboolean GstPylonCache::HasNewSettings() { return is_modified; }

void GstPylonCache::CreateCacheFile() {
  gchar* contents = NULL;
  gsize length = 0;

  contents = g_key_file_to_data(this->feature_cache_dict, &length, NULL);
  g_assert(contents != NULL);

  std::string err_msg;
  const bool ok = gst_pylon_cache_write_atomic(
      this->filepath, contents, static_cast<gssize>(length), &err_msg, this);
  g_free(contents);

  if (!ok) {
    throw Pylon::GenericException(err_msg.c_str(), __FILE__, __LINE__);
  }
}

void GstPylonCache::SetIntegerAttribute(const char* feature,
                                        const char* attribute,
                                        const gint64 val) {
  g_key_file_set_int64(this->feature_cache_dict, feature, attribute, val);
  is_modified = true;
}

void GstPylonCache::SetDoubleAttribute(const char* feature,
                                       const char* attribute,
                                       const gdouble val) {
  g_key_file_set_double(this->feature_cache_dict, feature, attribute, val);
  is_modified = true;
}

bool GstPylonCache::GetIntegerAttribute(const char* feature,
                                        const char* attribute, gint64& val) {
  GError* err = NULL;

  gint64 value =
      g_key_file_get_int64(this->feature_cache_dict, feature, attribute, &err);
  if (err) {
    GST_WARNING("Could not read values for feature %s from file %s: %s",
                feature, this->filepath.c_str(), err->message);
    g_error_free(err);
    return false;
  }
  val = value;
  return true;
}

bool GstPylonCache::GetDoubleAttribute(const char* feature,
                                       const char* attribute, gdouble& val) {
  GError* err = NULL;

  gdouble value =
      g_key_file_get_double(this->feature_cache_dict, feature, attribute, &err);
  if (err) {
    GST_WARNING("Could not read values for feature %s from file %s: %s",
                feature, this->filepath.c_str(), err->message);
    g_error_free(err);
    return false;
  }
  val = value;
  return true;
}

void GstPylonCache::SetIntProps(const gchar* feature_name, const gint64 min,
                                const gint64 max, const GParamFlags flags) {
  SetIntegerAttribute(feature_name, "min", min);
  SetIntegerAttribute(feature_name, "max", max);
  SetIntegerAttribute(feature_name, "flags", static_cast<gint64>(flags));
}
void GstPylonCache::SetDoubleProps(const gchar* feature_name, const gdouble min,
                                   const gdouble max, const GParamFlags flags) {
  SetDoubleAttribute(feature_name, "min", min);
  SetDoubleAttribute(feature_name, "max", max);
  SetIntegerAttribute(feature_name, "flags", static_cast<gint64>(flags));
}

bool GstPylonCache::GetIntProps(const gchar* feature_name, gint64& min,
                                gint64& max, GParamFlags& flags) {
  if (!GetIntegerAttribute(feature_name, "min", min)) {
    return false;
  }
  if (!GetIntegerAttribute(feature_name, "max", max)) {
    return false;
  }
  gint64 flag_val = 0;
  if (!GetIntegerAttribute(feature_name, "flags", flag_val)) {
    return false;
  }

  static constexpr gint64 kMaxSaneDimension = 32768;
  if ((g_strcmp0(feature_name, "Width") == 0 ||
       g_strcmp0(feature_name, "Height") == 0) &&
      (max > kMaxSaneDimension || min < 0 || min > max)) {
    GST_WARNING("Ignoring invalid cache entry for %s (min=%" G_GINT64_FORMAT
                " max=%" G_GINT64_FORMAT ")",
                feature_name, min, max);
    return false;
  }

  flags = static_cast<GParamFlags>(flag_val);

  return true;
}

bool GstPylonCache::GetDoubleProps(const char* feature_name, gdouble& min,
                                   gdouble& max, GParamFlags& flags) {
  if (!GetDoubleAttribute(feature_name, "min", min)) {
    return false;
  }
  if (!GetDoubleAttribute(feature_name, "max", max)) {
    return false;
  }

  gint64 flag_val = 0;
  if (!GetIntegerAttribute(feature_name, "flags", flag_val)) {
    return false;
  }

  flags = static_cast<GParamFlags>(flag_val);

  return true;
}

bool GstPylonCache::GetFlags(const gchar* feature_name, GParamFlags& flags) {
  gint64 flag_val = 0;
  if (!GetIntegerAttribute(feature_name, "flags", flag_val)) {
    return false;
  }
  flags = static_cast<GParamFlags>(flag_val);
  return true;
}

void GstPylonCache::SetFlags(const gchar* feature_name,
                             const GParamFlags flags) {
  SetIntegerAttribute(feature_name, "flags", static_cast<gint64>(flags));
}
