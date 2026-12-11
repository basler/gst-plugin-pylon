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

#pragma once

#include "gst/pylon/gstpylonglibraii.h"
#include "gstpylonbufferfactory.h"
#include "gstpylonimagehandler.h"
#include "gstpylonruntime.h"
#include "gstpylontypes.h"

#include <gst/gst.h>
#include <gst/pylon/gstpylonincludes.h>

#include <atomic>
#include <climits>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

/* Shared immutable ownership context for zero-copy buffers. Member order is
 * load-bearing: buffer_factory is destroyed before runtime (PylonTerminate). */
struct GstPylonBufferContext {
  GstPylonBufferContext(std::shared_ptr<GstPylonRuntime> rt,
                        std::shared_ptr<GstPylonBufferFactory> bf)
      : runtime(std::move(rt)), buffer_factory(std::move(bf)) {}

  std::shared_ptr<GstPylonRuntime> runtime;
  std::shared_ptr<GstPylonBufferFactory> buffer_factory;
  /* Counts zero-copy buffers currently held downstream; decremented when the
   * GstBuffer is released. */
  std::atomic<int> in_flight{0};
};

/* Member order is load-bearing: grab_result is destroyed first, then
 * context (buffer_factory -> runtime / PylonTerminate). */
struct GstPylonBufferRef {
  std::shared_ptr<GstPylonBufferContext> context;
  Pylon::CBaslerUniversalGrabResultPtr grab_result;
};

/* Data plane for frame capture, decompression, packed-mono unpacking,
 * zero-copy buffer wrapping, and pool starvation fallback. Owned by
 * GstPylonSession (control plane) and destroyed before camera and runtime. */
class CapturePipeline {
 public:
  using ReconnectCallback = std::function<gboolean(GError**)>;

  CapturePipeline(GstElement* element, std::shared_ptr<GstPylonRuntime> rt);
  ~CapturePipeline();

  CapturePipeline(const CapturePipeline&) = delete;
  CapturePipeline& operator=(const CapturePipeline&) = delete;

  void ConfigureBuffers(std::shared_ptr<GstPylonBufferFactory> factory,
                        GstPylonMemoryTypeEnum memory_type);
  GstPylonBufferFactory* BufferFactory() const;

  void RefreshDecompressor(Pylon::CBaslerUniversalInstantCamera& camera);
  Pylon::EGrabStrategy PrepareForStart(
      Pylon::CBaslerUniversalInstantCamera& camera);
  void Stop();
  void Reset();

  void Interrupt();
  void ClearInterrupt();
  bool IsInterrupted() const;
  bool WaitInterruptible(uint32_t timeout_ms);
  void ResetForReconnect();
  void SetClockCallback(GstPylonImageHandler::ClockCallback cb);
  void SetMaxPendingFrames(size_t max_pending_frames);
  void SetGrabTimeout(guint timeout_ms);

  GstPylonImageHandler& ImageHandler();

  gboolean Capture(Pylon::CBaslerUniversalInstantCamera& camera,
                   GstBuffer** buf, GstPylonCaptureErrorEnum capture_error,
                   GstClockTime* arrival_clock_time,
                   const ReconnectCallback& on_disconnect, GError** err);

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
  void TestFailNextGrabs(int count);
#endif

 private:
  gboolean CaptureCompressed(Pylon::CBaslerUniversalInstantCamera& camera,
                             Pylon::CBaslerUniversalGrabResultPtr& grab_result,
                             const Pylon::CompressionInfo_t& comp_info,
                             GstBuffer** buf, GError** err);
  gboolean UnpackPackedMono(const void* src, size_t src_size,
                            Pylon::EPixelType px_type, uint32_t width,
                            uint32_t height, size_t src_stride, GstBuffer** out,
                            GError** err);
  void AddResultMeta(GstBuffer* buf,
                     Pylon::CBaslerUniversalGrabResultPtr& grab_result_ptr,
                     gsize override_stride);
  GstPylonBufferRef* NewBufferRef(Pylon::CBaslerUniversalGrabResultPtr&& grab);

  /* Destroyed last within CapturePipeline so Pylon objects release before
   * runtime reference is dropped. */
  std::shared_ptr<GstPylonRuntime> runtime;
  GstElement* gstpylonsrc = nullptr;

  GstPylonImageHandler image_handler;
  std::shared_ptr<GstPylonBufferFactory> buffer_factory;
  GstPylonMemoryTypeEnum mem_type = MEM_SYSMEM;

  /* Zero-copy buffers held downstream. When it approaches the stream
   * grabber's MaxNumBuffer the camera would run out of buffers, so frames are
   * copied instead (see Capture). */
  std::shared_ptr<GstPylonBufferContext> buffer_context;
  std::atomic<int> max_in_flight{INT_MAX};
  std::atomic<guint> grab_timeout_ms{0};

  DynamicBufferPool copy_pool;

  Pylon::CImageDecompressor decompressor;
  Pylon::CImageFormatConverter mono_unpacker;
  bool compression_active = false;
  std::vector<uint8_t> decomp_scratch_buf;

#ifdef GST_PYLON_ENABLE_TEST_HOOKS
  std::atomic<int> test_fail_next_grabs{0};
#endif
};
