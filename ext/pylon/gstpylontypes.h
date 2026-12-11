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

#include "gst/pylon/gstpylonformatmapping.h"

#include <glib.h>
#include <gst/gstversion.h>

#include <string>
#include <string_view>

// clang-format off
#if GST_CHECK_VERSION(1, 24, 0)
#  define GST_PYLON_BAYER_FORMATS \
    "rggb, bggr, gbrg, grbg, " \
    "rggb10le, bggr10le, gbrg10le, grbg10le, " \
    "rggb12le, bggr12le, gbrg12le, grbg12le, " \
    "rggb16le, bggr16le, gbrg16le, grbg16le"
#else
#  define GST_PYLON_BAYER_FORMATS "rggb, bggr, gbrg, grbg"
#endif
// clang-format on

struct DeviceSelector {
  std::string user_name;
  std::string serial_number;
  int index = -1;

  bool operator==(const DeviceSelector& other) const {
    return user_name == other.user_name &&
           serial_number == other.serial_number && index == other.index;
  }
  bool operator!=(const DeviceSelector& other) const {
    return !(*this == other);
  }
};

struct SessionConfig {
  std::string user_set;
  std::string pfs_location;
  bool enable_correction = true;

  bool operator==(const SessionConfig& other) const {
    return user_set == other.user_set && pfs_location == other.pfs_location &&
           enable_correction == other.enable_correction;
  }
  bool operator!=(const SessionConfig& other) const {
    return !(*this == other);
  }
};

typedef enum {
  ENUM_KEEP = 0,
  ENUM_SKIP = 1,
  ENUM_ABORT = 2,
} GstPylonCaptureErrorEnum;

typedef enum {
  MEM_SYSMEM,
  MEM_NVMM,
} GstPylonMemoryTypeEnum;

#ifdef NVMM_ENABLED
typedef enum {
  ENUM_BLOCK_LINEAR = 0,
  ENUM_PITCH = 1,
} GstPylonNvsurfaceLayoutEnum;

#  define PROP_GPU_ID_DEFAULT 0
#  define PROP_NVSURFACE_LAYOUT_DEFAULT ENUM_PITCH
#endif

struct GstStPixelFormats {
  std::string_view st_name;
  PixelFormatMappingView format_map;
};
