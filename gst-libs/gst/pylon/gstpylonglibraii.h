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

#pragma once

#include <glib-object.h>
#include <gst/gst.h>

#include <memory>
#include <utility>

struct GstCapsDeleter {
  void operator()(GstCaps* caps) const noexcept {
    if (caps) {
      gst_caps_unref(caps);
    }
  }
};
using UniqueGstCaps = std::unique_ptr<GstCaps, GstCapsDeleter>;

struct GstBufferDeleter {
  void operator()(GstBuffer* buf) const noexcept {
    if (buf) {
      gst_buffer_unref(buf);
    }
  }
};
using UniqueGstBuffer = std::unique_ptr<GstBuffer, GstBufferDeleter>;

struct GstStructureDeleter {
  void operator()(GstStructure* st) const noexcept {
    if (st) {
      gst_structure_free(st);
    }
  }
};
using UniqueGstStructure = std::unique_ptr<GstStructure, GstStructureDeleter>;

template <typename T>
struct GObjectDeleter {
  void operator()(T* obj) const noexcept {
    if (obj) {
      g_object_unref(obj);
    }
  }
};
template <typename T>
using UniqueGObject = std::unique_ptr<T, GObjectDeleter<T>>;

struct GFreeDeleter {
  void operator()(gpointer ptr) const noexcept { g_free(ptr); }
};
using UniqueGChar = std::unique_ptr<gchar, GFreeDeleter>;

struct GErrorDeleter {
  void operator()(GError* err) const noexcept {
    if (err) {
      g_error_free(err);
    }
  }
};
using UniqueGError = std::unique_ptr<GError, GErrorDeleter>;

class ScopedGstBufferMap {
 public:
  ScopedGstBufferMap(GstBuffer* buf, GstMapFlags flags)
      : buf_(buf),
        mapped_(buf != nullptr && gst_buffer_map(buf, &info_, flags)) {}

  ~ScopedGstBufferMap() { Unmap(); }

  ScopedGstBufferMap(const ScopedGstBufferMap&) = delete;
  ScopedGstBufferMap& operator=(const ScopedGstBufferMap&) = delete;
  ScopedGstBufferMap(ScopedGstBufferMap&&) = delete;
  ScopedGstBufferMap& operator=(ScopedGstBufferMap&&) = delete;

  bool IsMapped() const { return mapped_; }
  GstMapInfo& Info() { return info_; }
  const GstMapInfo& Info() const { return info_; }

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

class ScopedGMutexLock {
 public:
  explicit ScopedGMutexLock(GMutex* mutex) : mutex_(mutex) {
    if (mutex_) {
      g_mutex_lock(mutex_);
      locked_ = true;
    }
  }

  explicit ScopedGMutexLock(GMutex& mutex) : ScopedGMutexLock(&mutex) {}

  ~ScopedGMutexLock() { unlock(); }

  ScopedGMutexLock(const ScopedGMutexLock&) = delete;
  ScopedGMutexLock& operator=(const ScopedGMutexLock&) = delete;
  ScopedGMutexLock(ScopedGMutexLock&&) = delete;
  ScopedGMutexLock& operator=(ScopedGMutexLock&&) = delete;

  void unlock() {
    if (locked_) {
      g_mutex_unlock(mutex_);
      locked_ = false;
    }
  }

 private:
  GMutex* mutex_ = nullptr;
  bool locked_ = false;
};

class ScopedGstObjectLock {
 public:
  explicit ScopedGstObjectLock(gpointer object) : object_(object) {
    if (object_) {
      GST_OBJECT_LOCK(object_);
    }
  }

  ~ScopedGstObjectLock() {
    if (object_) {
      GST_OBJECT_UNLOCK(object_);
    }
  }

  ScopedGstObjectLock(const ScopedGstObjectLock&) = delete;
  ScopedGstObjectLock& operator=(const ScopedGstObjectLock&) = delete;
  ScopedGstObjectLock(ScopedGstObjectLock&&) = delete;
  ScopedGstObjectLock& operator=(ScopedGstObjectLock&&) = delete;

 private:
  gpointer object_ = nullptr;
};

class DynamicBufferPool {
 public:
  DynamicBufferPool() = default;
  ~DynamicBufferPool() { Reset(); }

  DynamicBufferPool(const DynamicBufferPool&) = delete;
  DynamicBufferPool& operator=(const DynamicBufferPool&) = delete;

  DynamicBufferPool(DynamicBufferPool&& other) noexcept
      : pool_(std::exchange(other.pool_, nullptr)),
        buffer_size_(std::exchange(other.buffer_size_, 0)) {}

  DynamicBufferPool& operator=(DynamicBufferPool&& other) noexcept {
    if (this != &other) {
      Reset();
      pool_ = std::exchange(other.pool_, nullptr);
      buffer_size_ = std::exchange(other.buffer_size_, 0);
    }
    return *this;
  }

  GstBufferPool* Ensure(gsize size, guint min_buffers = 0,
                        guint max_buffers = 0) {
    if (size == 0 || size > static_cast<gsize>(G_MAXUINT)) {
      return nullptr;
    }
    if (pool_ && buffer_size_ == size) {
      return pool_;
    }

    Reset();
    GstBufferPool* new_pool = gst_buffer_pool_new();
    if (!new_pool) {
      return nullptr;
    }

    GstStructure* cfg = gst_buffer_pool_get_config(new_pool);
    gst_buffer_pool_config_set_params(cfg, nullptr, static_cast<guint>(size),
                                      min_buffers, max_buffers);
    if (gst_buffer_pool_set_config(new_pool, cfg) &&
        gst_buffer_pool_set_active(new_pool, TRUE)) {
      pool_ = new_pool;
      buffer_size_ = size;
      return pool_;
    }

    gst_object_unref(new_pool);
    return nullptr;
  }

  void Reset() noexcept {
    if (pool_) {
      gst_buffer_pool_set_active(pool_, FALSE);
      gst_object_unref(pool_);
      pool_ = nullptr;
    }
    buffer_size_ = 0;
  }

  void Adopt(GstBufferPool* pool, gsize size) noexcept {
    Reset();
    pool_ = pool;
    buffer_size_ = pool ? size : 0;
  }

  std::pair<GstBufferPool*, gsize> Release() noexcept {
    return {std::exchange(pool_, nullptr), std::exchange(buffer_size_, 0)};
  }

  GstBufferPool* Get() const noexcept { return pool_; }
  gsize BufferSize() const noexcept { return buffer_size_; }

 private:
  GstBufferPool* pool_ = nullptr;
  gsize buffer_size_ = 0;
};
