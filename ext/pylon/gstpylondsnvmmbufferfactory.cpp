/* Copyright (C) 2023 Basler AG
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

#include "gstpylondsnvmmbufferfactory.h"

#include "gstpylonnvmmcolor.h"

#if defined(__GNUC__)
#  include <stdlib.h>
#  include <unistd.h>
#endif

#include <cuda_runtime.h>
#include <gst/video/video.h>

#include <stdexcept>

GstPylonDsNvmmBufferFactory::GstPylonDsNvmmBufferFactory(
    const GstPylonNvsurfaceLayoutEnum nvsurface_layout, const guint gpu_id) {
  this->layout = NVBUF_LAYOUT_PITCH;
  this->create_params = {};
  this->gpu_id = gpu_id;

  switch (nvsurface_layout) {
    case ENUM_BLOCK_LINEAR:
      this->layout = NVBUF_LAYOUT_BLOCK_LINEAR;
      break;
    case ENUM_PITCH:
    default:
      this->layout = NVBUF_LAYOUT_PITCH;
      break;
  }
}

void GstPylonDsNvmmBufferFactory::SetConfig(const GstCaps* caps) {
  GstVideoInfo video_info = {};

  gst_video_info_from_caps(&video_info, caps);

  create_params.params.gpuId = this->gpu_id;
  create_params.params.width = video_info.width;
  create_params.params.height = video_info.height;

  /*
   * Plain YUYV/UYVY NVMM surfaces are limited range: conversions downstream
   * clamp to 16..235. Full-range caps (Basler YCbCr is 0..255) get the
   * extended-range surface formats.
   */
  create_params.params.colorFormat = gst_pylon_nvmm_color_format(
      video_info.finfo->format, video_info.colorimetry.range);

  create_params.params.isContiguous = true;
  create_params.params.layout = this->layout;
  create_params.params.memType = NVBUF_MEM_DEFAULT;

  create_params.memtag = NvBufSurfaceTag_CAMERA;
}

void GstPylonDsNvmmBufferFactory::AllocateBuffer(size_t buffer_size,
                                                 void** p_created_buffer,
                                                 intptr_t& buffer_context) {
  void* buffer_mem = nullptr;

  const size_t PAGE_SIZE = getpagesize();
  const size_t aligned_buffer_size = RoundUp(buffer_size, PAGE_SIZE);

  int ret = posix_memalign(&buffer_mem, PAGE_SIZE, aligned_buffer_size);
  if (ret != 0 || buffer_mem == nullptr) {
    *p_created_buffer = nullptr;
    buffer_context = 0;
    throw std::bad_alloc();
  }

  create_params.params.size = aligned_buffer_size;

  /*
   * The optimal approach would be to us the nvsurface being allocated below
   *  this commend for pylon directly (as the *create_buffer output). However
   *  nvsurface has some restrictive stride requirements which pylon is unable
   *  to support for all cameras. The current approach means having the
   *  g_malloc memory block for pylon which then will be copied over to the
   *  nvsurface one after capture.
   */
  int batch_size = 1;
  NvBufSurface* surf = nullptr;

  int alloc_ret = NvBufSurfaceAllocate(&surf, batch_size, &create_params);
  if (alloc_ret != 0 || surf == nullptr) {
    free(buffer_mem);
    *p_created_buffer = nullptr;
    buffer_context = 0;
    throw std::runtime_error("NvBufSurfaceAllocate failed");
  }
  surf->numFilled = 1;

  if (NvBufSurfaceMap(surf, -1, -1, NVBUF_MAP_READ_WRITE) != 0) {
    NvBufSurfaceDestroy(surf);
    free(buffer_mem);
    *p_created_buffer = nullptr;
    buffer_context = 0;
    throw std::runtime_error("NvBufSurfaceMap failed");
  }

  *p_created_buffer = buffer_mem;
  buffer_context = reinterpret_cast<intptr_t>(surf);
}

void GstPylonDsNvmmBufferFactory::FreeBuffer(void* p_created_buffer,
                                             intptr_t buffer_context) {
  NvBufSurface* surf = reinterpret_cast<NvBufSurface*>(buffer_context);

  if (surf) {
    NvBufSurfaceUnMap(surf, -1, -1);
    NvBufSurfaceDestroy(surf);
  }
  free(p_created_buffer);
}

void GstPylonDsNvmmBufferFactory::DestroyBufferFactory() {
  /* Owned by std::shared_ptr via Pylon::Cleanup_None; must not self-delete. */
  g_assert_not_reached();
}

gboolean gst_pylon_nvmm_copy_host_to_surface(
    NvBufSurface* surf, const void* src, size_t src_stride,
    size_t src_width_bytes, size_t height, gpointer user_data,
    GDestroyNotify notify, GstBuffer** out_buf, GError** err) {
  if (!surf || !src || !out_buf) {
    if (notify && user_data) {
      notify(user_data);
    }
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Invalid arguments for NVMM surface copy");
    return FALSE;
  }

  cudaError_t cuda_err = cudaMemcpy2D(
      surf->surfaceList[0].mappedAddr.addr[0], surf->surfaceList[0].pitch, src,
      src_stride, src_width_bytes, height, cudaMemcpyDefault);
  if (cuda_err != cudaSuccess) {
    if (notify && user_data) {
      notify(user_data);
    }
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Error copying memory to device: %s",
                cudaGetErrorString(cuda_err));
    return FALSE;
  }
  NvBufSurfaceSyncForDevice(surf, 0, 0);

  *out_buf =
      gst_buffer_new_wrapped_full(GST_MEMORY_FLAG_READONLY, surf, sizeof(*surf),
                                  0, sizeof(*surf), user_data, notify);
  if (!*out_buf) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Failed to wrap NVMM surface in GstBuffer");
    return FALSE;
  }

  return TRUE;
}
