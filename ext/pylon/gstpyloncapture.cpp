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

#ifdef NVMM_ENABLED
#  include "gstpylondsnvmmbufferfactory.h"
#endif

#include "gst/pylon/gstpylondebug.h"
#include "gst/pylon/gstpylonglibraii.h"
#include "gst/pylon/gstpylonincludes.h"
#include "gst/pylon/gstpylonmetaprivate.h"
#include "gstpyloncapturehelpers.h"
#include "gstpyloncapturepipeline.h"
#include "gstpylongendc.h"
#include "gstpylonpolicy.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

CapturePipeline::CapturePipeline(GstElement* element,
                                 std::shared_ptr<GstPylonRuntime> rt)
    : runtime(std::move(rt)), gstpylonsrc(element) {}

CapturePipeline::~CapturePipeline() { Reset(); }

void CapturePipeline::ConfigureBuffers(
    std::shared_ptr<GstPylonBufferFactory> factory,
    GstPylonMemoryTypeEnum memory_type) {
  buffer_factory = std::move(factory);
  mem_type = memory_type;
  buffer_context =
      std::make_shared<GstPylonBufferContext>(runtime, buffer_factory);
}

GstPylonBufferFactory* CapturePipeline::BufferFactory() const {
  return buffer_factory.get();
}

void CapturePipeline::RefreshDecompressor(
    Pylon::CBaslerUniversalInstantCamera& camera) {
  compression_active = false;
  try {
    GenApi::INodeMap& nodemap = camera.GetNodeMap();
    const Pylon::ECompressionMode mode =
        Pylon::CImageDecompressor::GetCompressionMode(nodemap);
    if (mode != Pylon::CompressionMode_Off) {
      decompressor.SetCompressionDescriptor(nodemap);
      compression_active = true;
      GST_INFO_OBJECT(gstpylonsrc,
                      "Initialized Pylon CImageDecompressor (mode=%d)",
                      static_cast<int>(mode));
    } else {
      decompressor.ResetCompressionDescriptor();
    }
  } catch (const GenICam::GenericException& e) {
    /* Cameras without Compression Beyond support or disabled descriptors */
    GST_DEBUG_OBJECT(gstpylonsrc, "Compression Beyond not active: %s",
                     e.GetDescription());
    decompressor.ResetCompressionDescriptor();
    compression_active = false;
  }
}

Pylon::EGrabStrategy CapturePipeline::PrepareForStart(
    Pylon::CBaslerUniversalInstantCamera& camera) {
  RefreshDecompressor(camera);

  /* A frame queue needs every frame from pylon, in order */
  const size_t max_pending_frames = image_handler.GetMaxPendingFrames();
  const Pylon::EGrabStrategy strategy =
      max_pending_frames > 1 ? Pylon::GrabStrategy_OneByOne
                             : Pylon::GrabStrategy_LatestImageOnly;

  /* Pending frames hold pylon grab buffers */
  if (max_pending_frames > 1 && camera.MaxNumBuffer.IsReadable()) {
    const gint64 max_num_buffer = camera.MaxNumBuffer.GetValue();
    if (static_cast<gint64>(max_pending_frames) >= max_num_buffer) {
      GST_WARNING_OBJECT(
          gstpylonsrc,
          "max-pending-frames (%" G_GSIZE_FORMAT
          ") should be well below stream::MaxNumBuffer (%" G_GINT64_FORMAT ")",
          static_cast<gsize>(max_pending_frames), max_num_buffer);
    }
  }

  /* Keep buffers in reserve for the grab engine and the pending frame queue.
   * With max_pending_frames=1 this leaves 2 buffers (1 active + 1 queued). */
  int limit = INT_MAX;
  if (camera.MaxNumBuffer.IsReadable()) {
    const gint64 reserve = static_cast<gint64>(max_pending_frames) + 1;
    limit = static_cast<int>(
        (std::max)(gint64{1}, camera.MaxNumBuffer.GetValue() - reserve));
  }
  max_in_flight.store(limit, std::memory_order_relaxed);

  return strategy;
}

void CapturePipeline::Stop() { copy_pool.Reset(); }

void CapturePipeline::Reset() {
  copy_pool.Reset();
  decompressor.ResetCompressionDescriptor();
  compression_active = false;
  decomp_scratch_buf.clear();
}

void CapturePipeline::Interrupt() { image_handler.InterruptWaitForImage(); }

void CapturePipeline::ClearInterrupt() { image_handler.ClearInterrupt(); }

bool CapturePipeline::IsInterrupted() const {
  return image_handler.IsInterrupted();
}

bool CapturePipeline::WaitInterruptible(uint32_t timeout_ms) {
  return image_handler.WaitInterruptible(timeout_ms);
}

void CapturePipeline::ResetForReconnect() { image_handler.ResetForReconnect(); }

void CapturePipeline::SetClockCallback(GstPylonImageHandler::ClockCallback cb) {
  image_handler.SetClockCallback(std::move(cb));
}

void CapturePipeline::SetMaxPendingFrames(size_t max_pending_frames) {
  image_handler.SetMaxPendingFrames(max_pending_frames);
}

void CapturePipeline::SetGrabTimeout(guint timeout_ms) {
  grab_timeout_ms.store(timeout_ms, std::memory_order_relaxed);
}

GstPylonImageHandler& CapturePipeline::ImageHandler() { return image_handler; }

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
void CapturePipeline::TestFailNextGrabs(int count) {
  test_fail_next_grabs.store(count, std::memory_order_relaxed);
}
#endif

GstPylonBufferRef* CapturePipeline::NewBufferRef(
    Pylon::CBaslerUniversalGrabResultPtr&& grab) {
  if (!buffer_context) {
    buffer_context =
        std::make_shared<GstPylonBufferContext>(runtime, buffer_factory);
  }
  buffer_context->in_flight.fetch_add(1, std::memory_order_relaxed);
  return new GstPylonBufferRef{buffer_context, std::move(grab)};
}

void CapturePipeline::AddResultMeta(
    GstBuffer* buf, Pylon::CBaslerUniversalGrabResultPtr& grab_result_ptr,
    gsize override_stride) {
  g_return_if_fail(buf);

  gst_buffer_add_pylon_meta_with_stride(buf, grab_result_ptr, override_stride);
}

static void free_ptr_grab_result(gpointer data) {
  g_return_if_fail(data);

  auto* ref = static_cast<GstPylonBufferRef*>(data);
  if (ref->context) {
    ref->context->in_flight.fetch_sub(1, std::memory_order_relaxed);
  }
  delete ref;
}

static void gst_pylon_post_capture_error_message(
    GstElement* elem, const gchar* action, gint skipped_count, uint32_t code,
    const std::string& description) {
  if (!elem) {
    return;
  }
  GstStructure* s = gst_structure_new(
      "pylonsrc-capture-error", "action", G_TYPE_STRING, action,
      "skipped-frames", G_TYPE_INT, skipped_count, "error-code", G_TYPE_UINT,
      static_cast<guint>(code), "description", G_TYPE_STRING,
      description.c_str(), NULL);
  gst_element_post_message(elem, gst_message_new_element(GST_OBJECT(elem), s));
}

gboolean CapturePipeline::UnpackPackedMono(const void* src, size_t src_size,
                                           Pylon::EPixelType px_type,
                                           uint32_t width, uint32_t height,
                                           size_t src_stride, GstBuffer** out,
                                           GError** err) {
  return gst_pylon_unpack_packed_mono(mono_unpacker, copy_pool, src, src_size,
                                      px_type, width, height, src_stride, out,
                                      err);
}

gboolean CapturePipeline::CaptureCompressed(
    Pylon::CBaslerUniversalInstantCamera& camera,
    Pylon::CBaslerUniversalGrabResultPtr& grab_result,
    const Pylon::CompressionInfo_t& comp_info, GstBuffer** buf, GError** err) {
  if (!gst_pylon_validate_compression_info(comp_info, err)) {
    return FALSE;
  }

  gsize effective_stride = 0;

  try {
    if (!decompressor.HasCompressionDescriptor()) {
      decompressor.SetCompressionDescriptor(camera.GetNodeMap());
      compression_active = true;
    }

    const Pylon::EPixelType px_type = comp_info.pixelType;
    const bool is_packed_mono = gst_pylon_is_packed_mono(px_type);

#ifdef NVMM_ENABLED
    if (MEM_NVMM == mem_type) {
      NvBufSurface* surf =
          reinterpret_cast<NvBufSurface*>(grab_result->GetBufferContext());

      decomp_scratch_buf.resize(comp_info.decompressedImageSize);
      size_t out_sz = decomp_scratch_buf.size();
      decompressor.DecompressImage(decomp_scratch_buf.data(), &out_sz,
                                   grab_result);

      size_t decomp_stride = 0;
      if (!Pylon::ComputeStride(decomp_stride, px_type,
                                static_cast<uint32_t>(comp_info.width),
                                comp_info.paddingX)) {
        decomp_stride = (static_cast<size_t>(comp_info.width) *
                         Pylon::BitPerPixel(px_type)) >>
                        3;
      }
      const size_t src_width = (static_cast<size_t>(comp_info.width) *
                                Pylon::BitPerPixel(px_type)) >>
                               3;

      auto* buffer_ref = NewBufferRef(std::move(grab_result));
      if (!gst_pylon_nvmm_copy_host_to_surface(
              surf, decomp_scratch_buf.data(), decomp_stride, src_width,
              comp_info.height, buffer_ref,
              static_cast<GDestroyNotify>(free_ptr_grab_result), buf, err)) {
        return FALSE;
      }

      effective_stride = decomp_stride;
      try {
        AddResultMeta(*buf, buffer_ref->grab_result, effective_stride);
      } catch (const Pylon::GenericException& e) {
        g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                    "Failed to attach Pylon meta: %s", e.GetDescription());
        gst_buffer_unref(*buf);
        *buf = NULL;
        return FALSE;
      }
      return TRUE;
    }
#endif

    if (is_packed_mono) {
      decomp_scratch_buf.resize(comp_info.decompressedImageSize);
      size_t out_sz = decomp_scratch_buf.size();
      decompressor.DecompressImage(decomp_scratch_buf.data(), &out_sz,
                                   grab_result);

      size_t decomp_stride = 0;
      Pylon::ComputeStride(decomp_stride, px_type,
                           static_cast<uint32_t>(comp_info.width),
                           comp_info.paddingX);

      if (!UnpackPackedMono(decomp_scratch_buf.data(), out_sz, px_type,
                            static_cast<uint32_t>(comp_info.width),
                            static_cast<uint32_t>(comp_info.height),
                            decomp_stride, buf, err)) {
        return FALSE;
      }
      effective_stride = static_cast<gsize>(comp_info.width) * 2;
    } else {
      const gsize dst_size = comp_info.decompressedImageSize;
      UniqueGstBuffer out_buf(
          gst_pylon_acquire_pooled_buffer(copy_pool, dst_size, err));
      if (!out_buf) {
        return FALSE;
      }
      ScopedGstBufferMap map(out_buf.get(), GST_MAP_WRITE);
      if (!map.IsMapped()) {
        g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NO_SPACE_LEFT,
                    "Failed to map output buffer for decompressed frame");
        return FALSE;
      }
      size_t out_sz = map.Info().size;
      decompressor.DecompressImage(map.Info().data, &out_sz, grab_result);
      map.Unmap();

      size_t decomp_stride = 0;
      if (Pylon::ComputeStride(decomp_stride, px_type,
                               static_cast<uint32_t>(comp_info.width),
                               comp_info.paddingX)) {
        effective_stride = decomp_stride;
      }
      *buf = out_buf.release();
    }
  } catch (const GenICam::GenericException& e) {
    g_set_error(err, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE,
                "Compression Beyond decompression failed: %s",
                e.GetDescription());
    return FALSE;
  }

  try {
    AddResultMeta(*buf, grab_result, effective_stride);
  } catch (const Pylon::GenericException& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Failed to attach Pylon meta: %s", e.GetDescription());
    gst_buffer_unref(*buf);
    *buf = NULL;
    return FALSE;
  }

  /* Decompressed data lives in the newly allocated GstBuffer; release Pylon
   * grab buffer back to the stream grabber immediately. */
  return TRUE;
}

gboolean CapturePipeline::Capture(Pylon::CBaslerUniversalInstantCamera& camera,
                                  GstBuffer** buf,
                                  GstPylonCaptureErrorEnum capture_error,
                                  GstClockTime* arrival_clock_time,
                                  const ReconnectCallback& on_disconnect,
                                  GError** err) {
  g_return_val_if_fail(buf, FALSE);
  g_return_val_if_fail(err && *err == NULL, FALSE);

  bool retry_grab = true;
  bool buffer_error = false;
  bool keep_failed_grab = false;
  gint retry_frame_counter = CaptureErrorDecision::ResetSkips();
  static const gint max_frames_to_skip = CaptureErrorDecision::kDefaultMaxSkips;
  GstPylonPendingFrame pending_frame;

  const uint32_t timeout_ms = grab_timeout_ms.load(std::memory_order_relaxed);

  while (retry_grab) {
    GstPylonImageHandlerResult wait_result =
        image_handler.WaitForImage(pending_frame, timeout_ms);

    if (wait_result == GstPylonImageHandlerResult::flushing) {
      return FALSE;
    }
    if (wait_result == GstPylonImageHandlerResult::timeout) {
      g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_READ,
                  "Timed out waiting %u ms for camera frame", timeout_ms);
      return FALSE;
    }
    if (wait_result == GstPylonImageHandlerResult::disconnected) {
      if (on_disconnect) {
        if (on_disconnect(err)) {
          continue;
        }
        return FALSE;
      }
      g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                  "Connection to camera was lost");
      return FALSE;
    }

    bool injected_failure = false;
#ifdef GST_PYLON_ENABLE_TEST_HOOKS
    {
      int cur = test_fail_next_grabs.load(std::memory_order_relaxed);
      while (cur > 0 && !test_fail_next_grabs.compare_exchange_weak(
                            cur, cur - 1, std::memory_order_relaxed)) {
      }
      if (cur > 0) {
        injected_failure = true;
      }
    }
#endif

    if (!injected_failure && pending_frame.grab->GrabSucceeded()) {
      break;
    }

    std::string error_message =
        injected_failure
            ? std::string("Injected test capture failure")
            : std::string(pending_frame.grab->GetErrorDescription());
    const uint32_t error_code =
        injected_failure ? 0xE1000001u : pending_frame.grab->GetErrorCode();
    const CaptureErrorDecision decision = CaptureErrorDecision::Evaluate(
        capture_error, retry_frame_counter, max_frames_to_skip);
    retry_frame_counter = decision.consecutive_skips;

    switch (decision.action) {
      case CaptureErrorAction::Keep:
        /* Deliver the buffer into pipeline even if pylon reports an error */
        GST_ELEMENT_WARNING(gstpylonsrc, LIBRARY, FAILED,
                            ("Capture failed. Keeping buffer."),
                            ("%s", error_message.c_str()));
        gst_pylon_post_capture_error_message(gstpylonsrc, "kept",
                                             retry_frame_counter, error_code,
                                             error_message);
        keep_failed_grab = true;
        retry_grab = false;
        break;
      case CaptureErrorAction::Skip:
        /* Retry to capture next buffer and release current pylon buffer */
        GST_ELEMENT_WARNING(gstpylonsrc, LIBRARY, FAILED,
                            ("Capture failed. Skipping buffer."),
                            ("%s", error_message.c_str()));
        gst_pylon_post_capture_error_message(gstpylonsrc, "skipped",
                                             retry_frame_counter, error_code,
                                             error_message);
        pending_frame.grab.Release();
        retry_grab = true;
        break;
      case CaptureErrorAction::Abort:
        if (decision.unknown_policy) {
          error_message = "Unknown capture-error policy (" +
                          std::to_string(static_cast<int>(capture_error)) +
                          "): " + error_message;
        } else {
          if (decision.max_skips_reached) {
            error_message = "Max number of allowed buffer skips reached (" +
                            std::to_string(max_frames_to_skip) +
                            "): " + error_message;
          }
          gst_pylon_post_capture_error_message(gstpylonsrc, "aborted",
                                               retry_frame_counter, error_code,
                                               error_message);
        }
        buffer_error = true;
        break;
    }

    if (buffer_error) {
      g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED, "%s",
                  error_message.c_str());
      return FALSE;
    }
  }

  if (arrival_clock_time) {
    *arrival_clock_time = pending_frame.arrival_time;
  }

  /* Check for Basler Compression Beyond compressed payloads before accessing
   * GetImageSize() / GetStride(), which throw on compressed grab results. */
  Pylon::CompressionInfo_t comp_info;
  bool is_compressed = false;
  if (pending_frame.grab->GrabSucceeded()) {
    try {
      if (compression_active ||
          pending_frame.grab->GetPayloadType() != Pylon::PayloadType_Image) {
        if (Pylon::CImageDecompressor::GetCompressionInfo(comp_info,
                                                          pending_frame.grab) &&
            comp_info.hasCompressedImage) {
          is_compressed = true;
        }
      }
    } catch (const GenICam::GenericException& e) {
      g_set_error(err, GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE,
                  "Failed to inspect compressed payload: %s",
                  e.GetDescription());
      return FALSE;
    }
  }

  if (is_compressed) {
    return CaptureCompressed(camera, pending_frame.grab, comp_info, buf, err);
  }

  gsize effective_stride = 0;

  /* Resolve image payload from either standard Image/Chunk payloads or GenDC
   * containers (GeV 3.0 GenDC-only and USB3 optional GenDC). */
  GstPylonResolvedPayload resolved;
  if (!gst_pylon_resolve_grab_payload(pending_frame.grab, keep_failed_grab,
                                      resolved, err)) {
    return FALSE;
  }

  GstPylonBufferRef* wrapped_ref = nullptr;

#ifdef NVMM_ENABLED
  if (MEM_NVMM == mem_type) {
    NvBufSurface* surf =
        reinterpret_cast<NvBufSurface*>(pending_frame.grab->GetBufferContext());

    /* calc src width in byte from pixel type info */
    const auto src_width_pix = resolved.width;
    const auto src_bit_per_pix = Pylon::BitPerPixel(resolved.pixel_type);

    g_assert(0 == (src_width_pix * src_bit_per_pix) % 8);
    const size_t src_width = (src_width_pix * src_bit_per_pix) >> 3;
    const size_t src_stride = resolved.stride > 0 ? resolved.stride : src_width;

    wrapped_ref = NewBufferRef(std::move(pending_frame.grab));
    if (!gst_pylon_nvmm_copy_host_to_surface(
            surf, resolved.data, src_stride, src_width, resolved.height,
            wrapped_ref, static_cast<GDestroyNotify>(free_ptr_grab_result), buf,
            err)) {
      return FALSE;
    }

    effective_stride = src_stride;
  } else {
#endif
    const Pylon::EPixelType px_type = resolved.pixel_type;
    if (!keep_failed_grab && gst_pylon_is_packed_mono(px_type)) {
      const uint32_t width = resolved.width;
      const uint32_t height = resolved.height;
      if (!UnpackPackedMono(resolved.data, resolved.size, px_type, width,
                            height, resolved.stride, buf, err)) {
        return FALSE;
      }
      effective_stride = static_cast<gsize>(width) * 2;

      try {
        AddResultMeta(*buf, pending_frame.grab, effective_stride);
      } catch (const Pylon::GenericException& e) {
        g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                    "Failed to attach Pylon meta: %s", e.GetDescription());
        gst_buffer_unref(*buf);
        *buf = NULL;
        return FALSE;
      }

      return TRUE;
    }

    if (resolved.stride > 0) {
      effective_stride = resolved.stride;
    }
    gsize buffer_size = resolved.size;

    /* Pool starvation guard: when downstream holds nearly all pylon buffers,
     * copy this frame and hand the pylon buffer straight back. */
    const int current_in_flight =
        buffer_context
            ? buffer_context->in_flight.load(std::memory_order_relaxed)
            : 0;
    if (current_in_flight >= max_in_flight.load(std::memory_order_relaxed)) {
      GST_WARNING_OBJECT(gstpylonsrc,
                         "Downstream holds %d pylon buffers (limit %d); "
                         "copying frame to avoid starving the camera",
                         current_in_flight, max_in_flight.load());
      GstBuffer* copy =
          gst_pylon_acquire_pooled_buffer(copy_pool, buffer_size, err);
      if (!copy) {
        return FALSE;
      }
      if (gst_buffer_fill(copy, 0, resolved.data, buffer_size) != buffer_size) {
        gst_buffer_unref(copy);
        g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NO_SPACE_LEFT,
                    "Failed to fill copy buffer for frame");
        return FALSE;
      }
      if (keep_failed_grab) {
        GST_BUFFER_FLAG_SET(copy, GST_BUFFER_FLAG_CORRUPTED);
      }
      try {
        AddResultMeta(copy, pending_frame.grab, effective_stride);
      } catch (const Pylon::GenericException& e) {
        g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                    "Failed to attach Pylon meta: %s", e.GetDescription());
        gst_buffer_unref(copy);
        return FALSE;
      }
      *buf = copy;
      return TRUE;
    }

    wrapped_ref = NewBufferRef(std::move(pending_frame.grab));
    *buf = gst_buffer_new_wrapped_full(
        static_cast<GstMemoryFlags>(0), resolved.data, buffer_size, 0,
        buffer_size, wrapped_ref,
        static_cast<GDestroyNotify>(free_ptr_grab_result));
#ifdef NVMM_ENABLED
  }
#endif

  if (keep_failed_grab) {
    GST_BUFFER_FLAG_SET(*buf, GST_BUFFER_FLAG_CORRUPTED);
  }

  try {
    AddResultMeta(*buf, wrapped_ref->grab_result, effective_stride);
  } catch (const Pylon::GenericException& e) {
    g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_FAILED,
                "Failed to attach Pylon meta: %s", e.GetDescription());
    gst_buffer_unref(*buf);
    *buf = NULL;
    return FALSE;
  }

  return TRUE;
}
