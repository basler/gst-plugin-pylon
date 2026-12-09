/* Copyright (C) 2026 Basler AG
 *
 * Camera-free unit tests for packed mono unpacking, padded-stride repacking,
 * pooled buffer reuse, and Compression Beyond status validation.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "gst/pylon/gstpylonmeta.h"
#include "gstpyloncapturehelpers.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define CHECK(cond, msg)                                                     \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
      return 1;                                                              \
    }                                                                        \
  } while (0)

namespace {

/* Pack 4x10-bit pixels into 5 bytes (PFNC Mono10p, LSB-first). */
void pack_mono10p_4px(const uint16_t px[4], uint8_t out[5]) {
  uint64_t bits = static_cast<uint64_t>(px[0] & 0x3FFu) |
                  (static_cast<uint64_t>(px[1] & 0x3FFu) << 10) |
                  (static_cast<uint64_t>(px[2] & 0x3FFu) << 20) |
                  (static_cast<uint64_t>(px[3] & 0x3FFu) << 30);
  for (int i = 0; i < 5; ++i) {
    out[i] = static_cast<uint8_t>((bits >> (i * 8)) & 0xFFu);
  }
}

/* Pack 2x12-bit pixels into 3 bytes (PFNC Mono12p, LSB-first). */
void pack_mono12p_2px(uint16_t p0, uint16_t p1, uint8_t out[3]) {
  uint32_t bits = static_cast<uint32_t>(p0 & 0xFFFu) |
                  (static_cast<uint32_t>(p1 & 0xFFFu) << 12);
  out[0] = static_cast<uint8_t>(bits & 0xFFu);
  out[1] = static_cast<uint8_t>((bits >> 8) & 0xFFu);
  out[2] = static_cast<uint8_t>((bits >> 16) & 0xFFu);
}

/* Pack 2x12-bit pixels into 3 bytes (GigE Vision Mono12Packed). */
void pack_mono12packed_2px(uint16_t p0, uint16_t p1, uint8_t out[3]) {
  out[0] = static_cast<uint8_t>((p0 >> 4) & 0xFFu);
  out[1] = static_cast<uint8_t>(((p1 & 0x0Fu) << 4) | (p0 & 0x0Fu));
  out[2] = static_cast<uint8_t>((p1 >> 4) & 0xFFu);
}

int test_is_packed_mono() {
  CHECK(gst_pylon_is_packed_mono(Pylon::PixelType_Mono10p),
        "Mono10p is packed");
  CHECK(gst_pylon_is_packed_mono(Pylon::PixelType_Mono12p),
        "Mono12p is packed");
  CHECK(gst_pylon_is_packed_mono(Pylon::PixelType_Mono12packed),
        "Mono12packed is packed");
  CHECK(!gst_pylon_is_packed_mono(Pylon::PixelType_Mono8),
        "Mono8 is not packed");
  CHECK(!gst_pylon_is_packed_mono(Pylon::PixelType_Mono10),
        "Mono10 is not packed");
  CHECK(!gst_pylon_is_packed_mono(Pylon::PixelType_Mono12),
        "Mono12 is not packed");
  CHECK(!gst_pylon_is_packed_mono(Pylon::PixelType_Mono16),
        "Mono16 is not packed");
  return 0;
}

int test_unpack_mono10p_and_padding() {
  Pylon::CImageFormatConverter unpacker;
  GstBufferPool* pool = nullptr;
  gsize pool_size = 0;

  const uint32_t width = 4;
  const uint32_t height = 2;
  const uint16_t expected[8] = {0, 1, 512, 1023, 100, 255, 768, 999};

  /* 4 pixels of 10-bit = 5 bytes/row; add 3 bytes padding => stride 8 */
  const size_t stride = 8;
  std::vector<uint8_t> packed(stride * height, 0xA5);
  pack_mono10p_4px(&expected[0], &packed[0]);
  pack_mono10p_4px(&expected[4], &packed[stride]);

  GstBuffer* out = nullptr;
  GError* err = nullptr;
  CHECK(gst_pylon_unpack_packed_mono(unpacker, &pool, &pool_size, packed.data(),
                                     packed.size(), Pylon::PixelType_Mono10p,
                                     width, height, stride, &out, &err),
        "Mono10p unpack succeeded");
  CHECK(err == nullptr, "no error on Mono10p unpack");
  CHECK(out != nullptr, "output buffer non-null");

  GstMapInfo map;
  CHECK(gst_buffer_map(out, &map, GST_MAP_READ), "map Mono10p output");
  CHECK(map.size == width * height * 2, "Mono10p output size is 16 bytes");
  const auto* pixels = reinterpret_cast<const uint16_t*>(map.data);
  for (size_t i = 0; i < 8; ++i) {
    CHECK(pixels[i] == expected[i], "Mono10p unpacked pixel matches expected");
  }
  gst_buffer_unmap(out, &map);
  gst_buffer_unref(out);

  /* Error paths */
  out = nullptr;
  CHECK(!gst_pylon_unpack_packed_mono(unpacker, &pool, &pool_size, nullptr, 16,
                                      Pylon::PixelType_Mono10p, width, height,
                                      stride, &out, &err),
        "null src rejected");
  CHECK(err != nullptr, "error set for null src");
  g_clear_error(&err);

  CHECK(!gst_pylon_unpack_packed_mono(
            unpacker, &pool, &pool_size, packed.data(), packed.size(),
            Pylon::PixelType_Mono8, width, height, stride, &out, &err),
        "non-packed Mono8 rejected");
  CHECK(err != nullptr, "error set for non-packed Mono8");
  g_clear_error(&err);

  gst_pylon_release_buffer_pool(&pool, &pool_size);
  return 0;
}

int test_unpack_mono12p_and_mono12packed() {
  Pylon::CImageFormatConverter unpacker;
  GstBufferPool* pool = nullptr;
  gsize pool_size = 0;

  const uint32_t width = 4;
  const uint32_t height = 2;
  const uint16_t expected[8] = {0, 1, 2048, 4095, 17, 513, 3000, 4094};

  /* Mono12p: 4 pixels = 6 bytes/row + 2 bytes padding => stride 8 */
  {
    const size_t stride = 8;
    std::vector<uint8_t> packed(stride * height, 0x5A);
    pack_mono12p_2px(expected[0], expected[1], &packed[0]);
    pack_mono12p_2px(expected[2], expected[3], &packed[3]);
    pack_mono12p_2px(expected[4], expected[5], &packed[stride + 0]);
    pack_mono12p_2px(expected[6], expected[7], &packed[stride + 3]);

    GstBuffer* out = nullptr;
    GError* err = nullptr;
    CHECK(gst_pylon_unpack_packed_mono(
              unpacker, &pool, &pool_size, packed.data(), packed.size(),
              Pylon::PixelType_Mono12p, width, height, stride, &out, &err),
          "Mono12p unpack succeeded");
    CHECK(err == nullptr && out != nullptr, "Mono12p output valid");

    GstMapInfo map;
    CHECK(gst_buffer_map(out, &map, GST_MAP_READ), "map Mono12p output");
    const auto* pixels = reinterpret_cast<const uint16_t*>(map.data);
    for (size_t i = 0; i < 8; ++i) {
      CHECK(pixels[i] == expected[i], "Mono12p pixel matches expected");
    }
    gst_buffer_unmap(out, &map);
    gst_buffer_unref(out);
  }

  /* Mono12Packed: 4 pixels = 6 bytes/row, tight stride 6 */
  {
    const size_t stride = 6;
    std::vector<uint8_t> packed(stride * height, 0);
    pack_mono12packed_2px(expected[0], expected[1], &packed[0]);
    pack_mono12packed_2px(expected[2], expected[3], &packed[3]);
    pack_mono12packed_2px(expected[4], expected[5], &packed[stride + 0]);
    pack_mono12packed_2px(expected[6], expected[7], &packed[stride + 3]);

    GstBuffer* out = nullptr;
    GError* err = nullptr;
    CHECK(gst_pylon_unpack_packed_mono(
              unpacker, &pool, &pool_size, packed.data(), packed.size(),
              Pylon::PixelType_Mono12packed, width, height, stride, &out, &err),
          "Mono12packed unpack succeeded");
    CHECK(err == nullptr && out != nullptr, "Mono12packed output valid");

    GstMapInfo map;
    CHECK(gst_buffer_map(out, &map, GST_MAP_READ), "map Mono12packed output");
    const auto* pixels = reinterpret_cast<const uint16_t*>(map.data);
    for (size_t i = 0; i < 8; ++i) {
      CHECK(pixels[i] == expected[i], "Mono12packed pixel matches expected");
    }
    gst_buffer_unmap(out, &map);
    gst_buffer_unref(out);
  }

  gst_pylon_release_buffer_pool(&pool, &pool_size);
  return 0;
}

int test_repack_padded_buffer() {
  GstVideoInfo vi;
  gst_video_info_init(&vi);
  CHECK(gst_video_info_set_format(&vi, GST_VIDEO_FORMAT_GRAY8, 6, 4),
        "init GRAY8 6x4 video info");

  GstBufferPool* pool = nullptr;
  gsize pool_size = 0;

  /* Build a padded 6x4 GRAY8 buffer with stride=12.
   * Note: GStreamer aligns GRAY8 plane stride to 4 bytes (width=6 -> stride=8).
   */
  const gsize padded_stride = 12;
  const gsize tight_stride =
      static_cast<gsize>(GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0));
  auto make_padded = [&]() -> GstBuffer* {
    GstBuffer* b = gst_buffer_new_allocate(nullptr, padded_stride * 4, nullptr);
    GstMapInfo map;
    gst_buffer_map(b, &map, GST_MAP_WRITE);
    std::memset(map.data, 0xEE, map.size);
    for (guint y = 0; y < 4; ++y) {
      for (guint x = 0; x < 6; ++x) {
        map.data[y * padded_stride + x] = static_cast<guint8>(y * 10 + x + 1);
      }
    }
    gst_buffer_unmap(b, &map);
    auto* meta = reinterpret_cast<GstPylonMeta*>(
        gst_buffer_add_meta(b, GST_PYLON_META_INFO, nullptr));
    meta->block_id = 77;
    meta->stride = padded_stride;
    GST_BUFFER_FLAG_SET(b, GST_BUFFER_FLAG_CORRUPTED);
    return b;
  };

  /* 1. Downstream supports GstVideoMeta -> zero-copy passthrough */
  {
    GstBuffer* in = make_padded();
    GstBuffer* out =
        gst_pylon_repack_padded_buffer(&vi, TRUE, &pool, &pool_size, in);
    CHECK(out == in, "downstream_video_meta=TRUE keeps original buffer");
    CHECK(gst_buffer_get_pylon_meta(out)->stride == padded_stride,
          "stride unchanged on passthrough");
    gst_buffer_unref(out);
  }

  /* 2. Downstream lacks GstVideoMeta -> repacked to tight stride */
  {
    GstBuffer* in = make_padded();
    GstBuffer* out =
        gst_pylon_repack_padded_buffer(&vi, FALSE, &pool, &pool_size, in);
    CHECK(out != in, "downstream_video_meta=FALSE repacks padded buffer");
    CHECK(gst_buffer_get_size(out) == tight_stride * 4,
          "repacked buffer has tight size");
    CHECK(GST_BUFFER_FLAG_IS_SET(out, GST_BUFFER_FLAG_CORRUPTED),
          "buffer flags preserved on repack");

    GstPylonMeta* meta = gst_buffer_get_pylon_meta(out);
    CHECK(meta != nullptr && meta->block_id == 77,
          "GstPylonMeta preserved on repack");
    CHECK(meta->stride == tight_stride,
          "GstPylonMeta::stride updated to tight stride");

    GstMapInfo map;
    CHECK(gst_buffer_map(out, &map, GST_MAP_READ), "map repacked buffer");
    for (guint y = 0; y < 4; ++y) {
      for (guint x = 0; x < 6; ++x) {
        CHECK(map.data[y * tight_stride + x] ==
                  static_cast<guint8>(y * 10 + x + 1),
              "repacked pixel matches");
      }
    }
    gst_buffer_unmap(out, &map);
    gst_buffer_unref(out);
  }

  /* 3. Already-tight buffer -> zero-copy passthrough */
  {
    GstBuffer* tight =
        gst_buffer_new_allocate(nullptr, tight_stride * 4, nullptr);
    auto* meta = reinterpret_cast<GstPylonMeta*>(
        gst_buffer_add_meta(tight, GST_PYLON_META_INFO, nullptr));
    meta->stride = tight_stride;
    GstBuffer* out =
        gst_pylon_repack_padded_buffer(&vi, FALSE, &pool, &pool_size, tight);
    CHECK(out == tight, "already-tight buffer is not copied");
    gst_buffer_unref(out);
  }

  /* 4. Truncated input buffer -> safe passthrough without crash */
  {
    GstBuffer* tiny = gst_buffer_new_allocate(nullptr, 4, nullptr);
    auto* meta = reinterpret_cast<GstPylonMeta*>(
        gst_buffer_add_meta(tiny, GST_PYLON_META_INFO, nullptr));
    meta->stride = padded_stride;
    GstBuffer* out =
        gst_pylon_repack_padded_buffer(&vi, FALSE, &pool, &pool_size, tiny);
    CHECK(out == tiny, "truncated buffer returns safely");
    gst_buffer_unref(out);
  }

  gst_pylon_release_buffer_pool(&pool, &pool_size);
  return 0;
}

int test_compression_info_validation() {
  Pylon::CompressionInfo_t info;
  GError* err = nullptr;

  info.compressionStatus = Pylon::CompressionStatus_Ok;
  CHECK(gst_pylon_validate_compression_info(info, &err),
        "CompressionStatus_Ok passes");
  CHECK(err == nullptr, "no error for CompressionStatus_Ok");

  info.compressionStatus = Pylon::CompressionStatus_BufferOverflow;
  CHECK(!gst_pylon_validate_compression_info(info, &err),
        "CompressionStatus_BufferOverflow rejected");
  CHECK(err != nullptr && err->domain == GST_STREAM_ERROR &&
            err->code == GST_STREAM_ERROR_DECODE,
        "BufferOverflow sets GST_STREAM_ERROR_DECODE");
  g_clear_error(&err);

  info.compressionStatus = Pylon::CompressionStatus_Error;
  CHECK(!gst_pylon_validate_compression_info(info, &err),
        "CompressionStatus_Error rejected");
  CHECK(err != nullptr, "CompressionStatus_Error sets GError");
  g_clear_error(&err);

  return 0;
}

int test_pooled_buffer_reuse() {
  GstBufferPool* pool = nullptr;
  gsize pool_size = 0;
  GError* err = nullptr;

  CHECK(gst_pylon_acquire_pooled_buffer(&pool, &pool_size, 0, &err) == nullptr,
        "zero size rejected");
  CHECK(err != nullptr, "error set for zero size");
  g_clear_error(&err);

  GstBuffer* b1 =
      gst_pylon_acquire_pooled_buffer(&pool, &pool_size, 4096, &err);
  CHECK(b1 != nullptr && err == nullptr, "first pooled buffer acquired");
  GstMapInfo m1;
  CHECK(gst_buffer_map(b1, &m1, GST_MAP_READ), "map b1");
  guint8* addr1 = m1.data;
  gst_buffer_unmap(b1, &m1);
  gst_buffer_unref(b1);

  GstBuffer* b2 =
      gst_pylon_acquire_pooled_buffer(&pool, &pool_size, 4096, &err);
  CHECK(b2 != nullptr && err == nullptr, "second pooled buffer acquired");
  GstMapInfo m2;
  CHECK(gst_buffer_map(b2, &m2, GST_MAP_READ), "map b2");
  guint8* addr2 = m2.data;
  gst_buffer_unmap(b2, &m2);
  CHECK(addr2 == addr1, "pooled buffer reuses backing memory address");
  gst_buffer_unref(b2);

  /* Resize reconfigures pool cleanly */
  GstBuffer* b3 =
      gst_pylon_acquire_pooled_buffer(&pool, &pool_size, 8192, &err);
  CHECK(b3 != nullptr && gst_buffer_get_size(b3) == 8192 && pool_size == 8192,
        "resized pooled buffer has new size");
  gst_buffer_unref(b3);

  gst_pylon_release_buffer_pool(&pool, &pool_size);
  CHECK(pool == nullptr && pool_size == 0, "pool released cleanly");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  gst_init(&argc, &argv);
  Pylon::PylonAutoInitTerm auto_init;

  if (test_is_packed_mono() != 0) return 1;
  if (test_unpack_mono10p_and_padding() != 0) return 1;
  if (test_unpack_mono12p_and_mono12packed() != 0) return 1;
  if (test_repack_padded_buffer() != 0) return 1;
  if (test_compression_info_validation() != 0) return 1;
  if (test_pooled_buffer_reuse() != 0) return 1;

  std::printf("ok: all generic_capture tests passed\n");
  return 0;
}
