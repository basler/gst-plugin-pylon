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

#pragma once

#include "gstpylondebug.h"

#include <errno.h>
#include <glib/gfileutils.h>
#include <glib/gstdio.h>
#ifdef _WIN32
#  include <process.h>
#else
#  include <unistd.h>
#endif

#include <string>

inline guint64 gst_pylon_cache_get_pid() {
#ifdef _WIN32
  return static_cast<guint64>(_getpid());
#else
  return static_cast<guint64>(getpid());
#endif
}

inline std::string gst_pylon_cache_build_filepath(const std::string& key,
                                                  const char* extension) {
  gchar* filename_hash = g_compute_checksum_for_string(
      G_CHECKSUM_SHA256, key.c_str(), static_cast<gssize>(key.size()));
  std::string filename_hash_str = filename_hash;
  g_free(filename_hash);

  std::string dirpath = std::string(g_get_user_cache_dir()) + "/gstpylon";

  constexpr gint kDirPermissions = 0700;
  if (g_mkdir_with_parents(dirpath.c_str(), kDirPermissions) == -1) {
    const int saved_errno = errno;
    GST_WARNING("Failed to create %s: %s", dirpath.c_str(),
                g_strerror(saved_errno));
  }

  return dirpath + "/" + filename_hash_str + extension;
}

/* Write to a process-unique temporary sibling with 0600 permissions and
 * atomically rename into place so concurrent pipelines starting on the same
 * camera model never collide or observe partially written cache files. */
inline bool gst_pylon_cache_write_atomic(const std::string& filepath,
                                         const char* contents, gssize length,
                                         std::string* error_out = nullptr,
                                         const void* disambiguator = nullptr) {
  const void* ptr_tag =
      disambiguator ? disambiguator : static_cast<const void*>(&filepath);
  gchar* tmp_path = g_strdup_printf(
      "%s.tmp.%" G_GUINT64_FORMAT ".%u.%p", filepath.c_str(),
      gst_pylon_cache_get_pid(), static_cast<guint>(g_random_int()), ptr_tag);

  GError* file_err = NULL;
#if defined(GLIB_VERSION_2_66) && GLIB_VERSION_MIN_REQUIRED >= GLIB_VERSION_2_66
  gboolean ret = g_file_set_contents_full(
      tmp_path, contents, length,
      static_cast<GFileSetContentsFlags>(G_FILE_SET_CONTENTS_CONSISTENT), 0600,
      &file_err);
#else
  gboolean ret = g_file_set_contents(tmp_path, contents, length, &file_err);
#endif

  if (!ret) {
    g_unlink(tmp_path);
    g_free(tmp_path);
    if (error_out) {
      *error_out = file_err ? file_err->message
                            : ("Failed to write cache file " + filepath);
    }
    if (file_err) {
      g_error_free(file_err);
    }
    return false;
  }

  (void)g_chmod(tmp_path, 0600);

  if (g_rename(tmp_path, filepath.c_str()) != 0) {
    const int saved_errno = errno;
    g_unlink(tmp_path);
    g_free(tmp_path);
    if (error_out) {
      *error_out = "Failed to commit cache file " + filepath + ": " +
                   std::string(g_strerror(saved_errno));
    }
    return false;
  }

  g_free(tmp_path);
  return true;
}
