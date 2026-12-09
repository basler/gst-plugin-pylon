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

#ifndef _GST_PYLON_CAPTURE_HELPERS_H_
#define _GST_PYLON_CAPTURE_HELPERS_H_

#include <gst/gst.h>
#include <gst/pylon/gstpylonincludes.h>
#include <gst/video/video.h>

#include <cstddef>
#include <cstdint>

/* Packed (bit-stream) monochrome formats cannot be exposed as raw GStreamer
 * video. Unpacked Mono10/Mono12 are passed through zero-copy as LSB-aligned
 * GRAY16_LE. */
inline bool gst_pylon_is_packed_mono(Pylon::EPixelType px_type) {
  return px_type == Pylon::PixelType_Mono10p ||
         px_type == Pylon::PixelType_Mono12p ||
         px_type == Pylon::PixelType_Mono12packed;
}

/* Lazily allocate or reconfigure an unbounded GstBufferPool for copy,
 * decompression, unpack, and repack paths so large frames reuse pages instead
 * of hitting mmap/munmap + page-zeroing on every frame. */
GstBuffer* gst_pylon_acquire_pooled_buffer(GstBufferPool** pool,
                                           gsize* pool_size, gsize size,
                                           GError** err);

void gst_pylon_release_buffer_pool(GstBufferPool** pool, gsize* pool_size);

/* Validate Basler Compression Beyond CompressionInfo_t before decompression. */
gboolean gst_pylon_validate_compression_info(
    const Pylon::CompressionInfo_t& comp_info, GError** err);

/* Unpack bit-packed monochrome (Mono10p / Mono12p / Mono12Packed) into an
 * LSB-aligned GRAY16_LE buffer using Pylon::CImageFormatConverter. */
gboolean gst_pylon_unpack_packed_mono(Pylon::CImageFormatConverter& unpacker,
                                      GstBufferPool** pool, gsize* pool_size,
                                      const void* src, size_t src_size,
                                      Pylon::EPixelType px_type, uint32_t width,
                                      uint32_t height, size_t src_stride,
                                      GstBuffer** out, GError** err);

/* Without GstVideoMeta downstream assumes the tight stride of the negotiated
 * format. If the camera pads rows, repack into a tightly packed buffer. */
GstBuffer* gst_pylon_repack_padded_buffer(const GstVideoInfo* vi,
                                          gboolean downstream_video_meta,
                                          GstBufferPool** pool,
                                          gsize* pool_size, GstBuffer* buf);

#endif
