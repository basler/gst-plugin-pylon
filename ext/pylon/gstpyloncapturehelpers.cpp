/* Copyright (C) 2026 Basler AG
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

#include "gst/pylon/gstpylonmeta.h"
#include "gstpyloncapturehelpers.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <memory>

namespace {

using ScopedGstBuffer = std::unique_ptr<GstBuffer, decltype(&gst_buffer_unref)>;

class ScopedGstBufferMap {
 public:
  ScopedGstBufferMap(GstBuffer* buf, GstMapFlags flags)
      : buf_(buf),
        mapped_(buf != nullptr && gst_buffer_map(buf, &info_, flags)) {}

  ~ScopedGstBufferMap() { Unmap(); }

  ScopedGstBufferMap(const ScopedGstBufferMap&) = delete;
  ScopedGstBufferMap& operator=(const ScopedGstBufferMap&) = delete;

  bool IsMapped() const { return mapped_; }
  GstMapInfo& Info() { return info_; }

  void Unmap() {
    if (mapped_) {
      gst_buffer_unmap(buf_, &info_);
      mapped_ = false;
    }
  }

 private:
  GstBuffer* buf_ = nullptr;
  GstMapInfo info_{};
  bool mapped_ = false;
};

}  // namespace

void gst_pylon_release_buffer_pool(GstBufferPool** pool, gsize* pool_size) {
  if (pool && *pool) {
    gst_buffer_pool_set_active(*pool, FALSE);
    gst_object_unref(*pool);
    *pool = nullptr;
  }
  if (pool_size) {
    *pool_size = 0;
  }
}

GstBuffer* gst_pylon_acquire_pooled_buffer(GstBufferPool** pool,
                                           gsize* pool_size, gsize size,
                                           GError** err) {
  if (size == 0) {
    g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NO_SPACE_LEFT,
                "Cannot allocate zero-sized output buffer");
    return nullptr;
  }

  GstBuffer* buf = nullptr;
  if (pool && pool_size && size <= static_cast<gsize>(UINT_MAX)) {
    if (*pool == nullptr || *pool_size != size) {
      gst_pylon_release_buffer_pool(pool, pool_size);
      GstBufferPool* new_pool = gst_buffer_pool_new();
      if (new_pool) {
        GstStructure* cfg = gst_buffer_pool_get_config(new_pool);
        gst_buffer_pool_config_set_params(cfg, nullptr,
                                          static_cast<guint>(size), 0, 0);
        if (gst_buffer_pool_set_config(new_pool, cfg) &&
            gst_buffer_pool_set_active(new_pool, TRUE)) {
          *pool = new_pool;
          *pool_size = size;
        } else {
          gst_object_unref(new_pool);
        }
      }
    }
    if (*pool) {
      GstFlowReturn flow = gst_buffer_pool_acquire_buffer(*pool, &buf, nullptr);
      if (flow != GST_FLOW_OK) {
        buf = nullptr;
      }
    }
  }

  if (!buf) {
    buf = gst_buffer_new_allocate(nullptr, size, nullptr);
  }
  if (!buf) {
    g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NO_SPACE_LEFT,
                "Failed to allocate output buffer of %" G_GSIZE_FORMAT " bytes",
                size);
  }
  return buf;
}

gboolean gst_pylon_validate_compression_info(
    const Pylon::CompressionInfo_t& comp_info, GError** err) {
  if (comp_info.compressionStatus != Pylon::CompressionStatus_Ok) {
    g_set_error(err, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE,
                "Camera failed to compress frame (CompressionStatus=%d); "
                "increase BslImageCompressionRatio or use lossless mode",
                static_cast<int>(comp_info.compressionStatus));
    return FALSE;
  }
  return TRUE;
}

gboolean gst_pylon_unpack_packed_mono(Pylon::CImageFormatConverter& unpacker,
                                      GstBufferPool** pool, gsize* pool_size,
                                      const void* src, size_t src_size,
                                      Pylon::EPixelType px_type, uint32_t width,
                                      uint32_t height, size_t src_stride,
                                      GstBuffer** out, GError** err) {
  g_return_val_if_fail(out != nullptr, FALSE);
  if (!src || src_size == 0 || width == 0 || height == 0 ||
      !gst_pylon_is_packed_mono(px_type)) {
    g_set_error(err, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE,
                "Invalid packed mono input parameters");
    return FALSE;
  }

  const size_t packed_row_bytes =
      (static_cast<size_t>(width) * Pylon::BitPerPixel(px_type) + 7) / 8;
  const size_t padding_x =
      src_stride > packed_row_bytes ? src_stride - packed_row_bytes : 0;
  const gsize dst_size = static_cast<gsize>(width) * height * 2;

  ScopedGstBuffer out_buf(
      gst_pylon_acquire_pooled_buffer(pool, pool_size, dst_size, err),
      gst_buffer_unref);
  if (!out_buf) {
    return FALSE;
  }

  ScopedGstBufferMap map(out_buf.get(), GST_MAP_WRITE);
  if (!map.IsMapped()) {
    g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NO_SPACE_LEFT,
                "Failed to map output buffer for packed mono frame");
    return FALSE;
  }

  try {
    unpacker.OutputPixelFormat = Pylon::PixelType_Mono16;
    unpacker.OutputBitAlignment = Pylon::OutputBitAlignment_LsbAligned;
    unpacker.OutputPaddingX = 0;
    unpacker.Convert(map.Info().data, map.Info().size, src, src_size, px_type,
                     width, height, padding_x, Pylon::ImageOrientation_TopDown);
  } catch (const GenICam::GenericException& e) {
    g_set_error(err, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE,
                "Failed to unpack packed mono frame: %s", e.GetDescription());
    return FALSE;
  }
  map.Unmap();
  *out = out_buf.release();
  return TRUE;
}

GstBuffer* gst_pylon_repack_padded_buffer(const GstVideoInfo* vi,
                                          gboolean downstream_video_meta,
                                          GstBufferPool** pool,
                                          gsize* pool_size, GstBuffer* buf) {
  if (!vi || !buf) {
    return buf;
  }

  GstPylonMeta* meta = gst_buffer_get_pylon_meta(buf);
  if (downstream_video_meta || !meta || meta->stride == 0 ||
      GST_VIDEO_INFO_FORMAT(vi) == GST_VIDEO_FORMAT_UNKNOWN ||
      GST_VIDEO_INFO_N_PLANES(vi) != 1) {
    return buf;
  }

  const gsize tight = static_cast<gsize>(GST_VIDEO_INFO_PLANE_STRIDE(vi, 0));
  if (meta->stride == tight) {
    return buf;
  }

  const guint height = GST_VIDEO_INFO_HEIGHT(vi);
  if (height == 0) {
    return buf;
  }
  const gsize row = std::min<gsize>(tight, meta->stride);
  GError* alloc_err = nullptr;
  GstBuffer* out = gst_pylon_acquire_pooled_buffer(pool, pool_size,
                                                   tight * height, &alloc_err);
  if (!out) {
    g_clear_error(&alloc_err);
    return buf;
  }

  GstMapInfo in_map, out_map;
  if (!gst_buffer_map(buf, &in_map, GST_MAP_READ)) {
    gst_buffer_unref(out);
    return buf;
  }
  if (in_map.size < meta->stride * (height - 1) + row ||
      !gst_buffer_map(out, &out_map, GST_MAP_WRITE)) {
    gst_buffer_unmap(buf, &in_map);
    gst_buffer_unref(out);
    return buf;
  }

  for (guint y = 0; y < height; ++y) {
    std::memcpy(out_map.data + y * tight, in_map.data + y * meta->stride, row);
  }
  gst_buffer_unmap(out, &out_map);
  gst_buffer_unmap(buf, &in_map);

  gst_buffer_copy_into(out, buf,
                       static_cast<GstBufferCopyFlags>(GST_BUFFER_COPY_FLAGS |
                                                       GST_BUFFER_COPY_META),
                       0, -1);
  GstPylonMeta* new_meta = gst_buffer_get_pylon_meta(out);
  if (new_meta) {
    new_meta->stride = tight;
  }
  gst_buffer_unref(buf);
  return out;
}
