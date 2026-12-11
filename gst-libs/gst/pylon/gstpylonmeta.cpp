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

#include "gstpylondebug.h"
#include "gstpylonmeta.h"
#include "gstpylonmetaprivate.h"
#include "gstpylonselectorutil.h"

#include <gst/pylon/gstpylonincludes.h>
#include <gst/video/video.h>

/* prototypes */
static gboolean gst_pylon_meta_init(GstMeta* meta, gpointer params,
                                    GstBuffer* buffer);
static void gst_pylon_meta_free(GstMeta* meta, GstBuffer* buffer);
static gboolean gst_pylon_meta_transform(GstBuffer* dest, GstMeta* meta,
                                         GstBuffer* buffer, GQuark type,
                                         gpointer data);
static void gst_pylon_meta_add_chunk_as_meta(GstStructure* st,
                                             GenApi::INode* node,
                                             GenApi::INode* selector_node,
                                             gint64 selector_value);
static void gst_pylon_meta_fill_result_chunks(
    GstPylonMeta* self,
    const Pylon::CBaslerUniversalGrabResultPtr& grab_result_ptr);

GType gst_pylon_meta_api_get_type(void) {
  static GType type = 0;
  static const gchar* tags[] = {GST_META_TAG_VIDEO_STR, NULL};

  if (g_once_init_enter(&type)) {
    GType _type = gst_meta_api_type_register("GstPylonMetaAPI", tags);
    g_once_init_leave(&type, _type);
  }
  return type;
}

const GstMetaInfo* gst_pylon_meta_get_info(void) {
  static const GstMetaInfo* info = NULL;

  if (g_once_init_enter(&info)) {
    const GstMetaInfo* meta = gst_meta_register(
        GST_PYLON_META_API_TYPE, "GstPylonMeta", sizeof(GstPylonMeta),
        gst_pylon_meta_init, gst_pylon_meta_free, gst_pylon_meta_transform);
    g_once_init_leave(&info, meta);
  }
  return info;
}

static void gst_pylon_meta_add_chunk_as_meta(GstStructure* st,
                                             GenApi::INode* node,
                                             GenApi::INode* selector_node,
                                             gint64 selector_value) {
  g_return_if_fail(st);
  g_return_if_fail(node);

  GValue value = G_VALUE_INIT;
  gboolean is_valid = TRUE;
  gchar* name = NULL;

  if (selector_node) {
    switch (selector_node->GetPrincipalInterfaceType()) {
      case GenApi::intfIEnumeration: {
        Pylon::CEnumParameter selparam(selector_node);
        GenApi::IEnumEntry* entry = selparam.GetEntry(selector_value);
        if (!entry) {
          GST_WARNING("Chunk %s not added: selector entry %" G_GINT64_FORMAT
                      " not found for selector %s",
                      node->GetName().c_str(), selector_value,
                      selector_node->GetName().c_str());
          return;
        }
        selparam.SetIntValue(selector_value);
        name = g_strdup_printf("%s-%s", node->GetName().c_str(),
                               entry->GetSymbolic().c_str());
        break;
      }
      case GenApi::intfIInteger: {
        Pylon::CIntegerParameter selparam(selector_node);
        selparam.SetValue(selector_value);
        name = g_strdup_printf("%s-%" G_GINT64_FORMAT, node->GetName().c_str(),
                               selector_value);
        break;
      }
      default:
        GST_WARNING("Chunk %s not added: unsupported selector type %d for %s",
                    node->GetName().c_str(),
                    selector_node->GetPrincipalInterfaceType(),
                    selector_node->GetName().c_str());
        return;
    }
  } else {
    name = g_strdup(node->GetName().c_str());
  }

  GenApi::EInterfaceType iface = node->GetPrincipalInterfaceType();
  switch (iface) {
    case GenApi::intfIInteger:
      g_value_init(&value, G_TYPE_INT64);
      g_value_set_int64(&value, Pylon::CIntegerParameter(node).GetValue());
      break;
    case GenApi::intfIBoolean:
      g_value_init(&value, G_TYPE_BOOLEAN);
      g_value_set_boolean(&value, Pylon::CBooleanParameter(node).GetValue());
      break;
    case GenApi::intfIFloat:
      g_value_init(&value, G_TYPE_DOUBLE);
      g_value_set_double(&value, Pylon::CFloatParameter(node).GetValue());
      break;
    case GenApi::intfIString:
      g_value_init(&value, G_TYPE_STRING);
      g_value_set_string(&value, Pylon::CStringParameter(node).GetValue());
      break;
    case GenApi::intfIEnumeration:
      g_value_init(&value, G_TYPE_STRING);
      g_value_set_string(&value,
                         Pylon::CEnumParameter(node).GetValue().c_str());
      break;
    default:
      is_valid = FALSE;
      GST_WARNING("Chunk %s not added. Chunk of type %d is not supported", name,
                  node->GetPrincipalInterfaceType());
      break;
  }

  if (is_valid) {
    gst_structure_set_value(st, name, &value);
  }

  g_value_unset(&value);
  g_free(name);
}

void gst_pylon_meta_fill_chunks_from_nodemap(GstStructure* st,
                                             GenApi::INodeMap& chunk_nodemap) {
  g_return_if_fail(st);

  GenApi::NodeList_t chunk_nodes;
  chunk_nodemap.GetNodes(chunk_nodes);

  for (auto& node : chunk_nodes) {
    GenApi::INode* selector_node = NULL;
    gint64 selector_value = 0;

    /* Only take into account valid Chunk nodes */
    auto sel_node = dynamic_cast<GenApi::ISelector*>(node);
    if (!GenApi::IsAvailable(node) || !node->IsFeature() ||
        (node->GetName() == "Root") || !sel_node || sel_node->IsSelector()) {
      continue;
    }

    std::vector<std::string> enum_values;
    try {
      enum_values = gst_pylon_process_selector_features(node, &selector_node);
    } catch (const Pylon::GenericException& e) {
      GST_WARNING("Chunk %s not added: %s", node->GetName().c_str(),
                  e.GetDescription());
      continue;
    }

    /* If the number of selector values (stored in enum_values) is 1, leave
     * selector_node NULL, hence treating the feature as a "direct" one. */
    if (1 == enum_values.size()) {
      selector_node = NULL;
    }

    Pylon::CEnumParameter enum_param;
    const GenApi::EInterfaceType selector_type =
        selector_node ? selector_node->GetPrincipalInterfaceType()
                      : GenApi::intfIBase;
    if (selector_node && selector_type == GenApi::intfIEnumeration) {
      enum_param.Attach(selector_node);
    }

    for (auto const& sel_pair : enum_values) {
      if (selector_node) {
        if (selector_type == GenApi::intfIEnumeration) {
          GenApi::IEnumEntry* entry =
              enum_param.IsValid() ? enum_param.GetEntryByName(sel_pair.c_str())
                                   : nullptr;
          if (!entry) {
            GST_WARNING("Chunk %s-%s not added: selector entry not found",
                        node->GetName().c_str(), sel_pair.c_str());
            continue;
          }
          selector_value = entry->GetValue();
        } else if (selector_type == GenApi::intfIInteger) {
          gint64 parsed = 0;
          GError* parse_err = NULL;
          if (!g_ascii_string_to_signed(sel_pair.c_str(), 10, G_MININT64,
                                        G_MAXINT64, &parsed, &parse_err)) {
            GST_WARNING("Chunk %s-%s not added: invalid integer selector (%s)",
                        node->GetName().c_str(), sel_pair.c_str(),
                        parse_err ? parse_err->message : "parse error");
            g_clear_error(&parse_err);
            continue;
          }
          selector_value = parsed;
        } else {
          GST_WARNING("Chunk %s-%s not added: unsupported selector type %d",
                      node->GetName().c_str(), sel_pair.c_str(), selector_type);
          continue;
        }
      }
      try {
        gst_pylon_meta_add_chunk_as_meta(st, node, selector_node,
                                         selector_value);
      } catch (const Pylon::GenericException& e) {
        GST_WARNING("Chunk %s-%s not added: %s", node->GetName().c_str(),
                    sel_pair.c_str(), e.GetDescription());
      }
    }
  }
}

static void gst_pylon_meta_fill_result_chunks(
    GstPylonMeta* self,
    const Pylon::CBaslerUniversalGrabResultPtr& grab_result_ptr) {
  g_return_if_fail(self);
  gst_pylon_meta_fill_chunks_from_nodemap(
      self->chunks, grab_result_ptr->GetChunkDataNodeMap());
}

/* Extract image metadata from either a regular image grab result or a GenDC
 * container's primary image component. Note: any CPylonDataContainer /
 * CPylonDataComponent created here is destroyed before returning so the grab
 * result's buffer refcount is not held past this call. */
static void gst_pylon_extract_meta_geometry(
    const Pylon::CBaslerUniversalGrabResultPtr& grab_result_ptr,
    GstPylonMeta* self, gsize override_stride) {
  if (grab_result_ptr->GrabSucceeded() &&
      grab_result_ptr->GetPayloadType() == Pylon::PayloadType_GenDC) {
    try {
      Pylon::CPylonDataComponent comp =
          grab_result_ptr->GetFirstImageDataComponent(false);
      if (comp.IsValid()) {
        self->offset.offset_x = comp.GetOffsetX();
        self->offset.offset_y = comp.GetOffsetY();
        const uint64_t comp_ts = comp.GetTimeStamp();
        self->timestamp =
            comp_ts != 0 ? comp_ts : grab_result_ptr->GetTimeStamp();
        if (override_stride > 0) {
          self->stride = override_stride;
        } else {
          size_t comp_stride = 0;
          self->stride = comp.GetStride(comp_stride) ? comp_stride : 0;
        }
        return;
      }
    } catch (const GenICam::GenericException& e) {
      /* Fall back to grab result top-level fields below */
      GST_LOG("Falling back from GenDC metadata to grab result fields: %s",
              e.GetDescription());
    }
  }

  self->offset.offset_x = grab_result_ptr->GetOffsetX();
  self->offset.offset_y = grab_result_ptr->GetOffsetY();
  self->timestamp = grab_result_ptr->GetTimeStamp();
  if (override_stride > 0) {
    self->stride = override_stride;
  } else {
    try {
      if (!grab_result_ptr->GetStride(self->stride)) {
        self->stride = 0;
      }
    } catch (const Pylon::GenericException&) {
      self->stride = 0;
    }
  }
}

void gst_buffer_add_pylon_meta_with_stride(
    GstBuffer* buffer,
    const Pylon::CBaslerUniversalGrabResultPtr& grab_result_ptr,
    gsize override_stride) {
  g_return_if_fail(buffer != NULL);

  GST_LOG("Adding Pylon chunk meta to buffer %" GST_PTR_FORMAT,
          static_cast<gpointer>(buffer));

  GstPylonMeta* self = reinterpret_cast<GstPylonMeta*>(
      gst_buffer_add_meta(buffer, GST_PYLON_META_INFO, NULL));
  if (!self) {
    GST_WARNING("Failed to attach GstPylonMeta to buffer %" GST_PTR_FORMAT,
                static_cast<gpointer>(buffer));
    return;
  }

  /* Add meta to GstPylonMeta */
  const guint64 raw_block_id = grab_result_ptr->GetBlockID();
  self->image_number = grab_result_ptr->GetImageNumber();
  self->block_id =
      (raw_block_id != G_MAXUINT64) ? raw_block_id : self->image_number;
  self->skipped_images = grab_result_ptr->GetNumberOfSkippedImages();
  gst_pylon_extract_meta_geometry(grab_result_ptr, self, override_stride);

  if (grab_result_ptr->IsChunkDataAvailable()) {
    gst_pylon_meta_fill_result_chunks(self, grab_result_ptr);
  }
}

void gst_buffer_add_pylon_meta(
    GstBuffer* buffer,
    const Pylon::CBaslerUniversalGrabResultPtr& grab_result_ptr) {
  gst_buffer_add_pylon_meta_with_stride(buffer, grab_result_ptr, 0);
}

static gboolean gst_pylon_meta_init(GstMeta* meta, gpointer params,
                                    GstBuffer* buffer) {
  GstPylonMeta* pylon_meta = reinterpret_cast<GstPylonMeta*>(meta);

  (void)params;
  (void)buffer;
  pylon_meta->chunks = gst_structure_new_empty("meta/x-pylon");

  return TRUE;
}

static void gst_pylon_meta_free(GstMeta* meta, GstBuffer* buffer) {
  GstPylonMeta* pylon_meta = reinterpret_cast<GstPylonMeta*>(meta);

  (void)buffer;
  gst_structure_free(pylon_meta->chunks);
}

/* Whole-buffer copies keep the pylon meta (e.g. buffer copies for pool
 * starvation fallbacks or downstream elements copying with
 * GST_BUFFER_COPY_META). Partial copies (sub-buffers) cannot carry the
 * per-frame values faithfully. */
static gboolean gst_pylon_meta_transform(GstBuffer* dest, GstMeta* meta,
                                         GstBuffer* buffer, GQuark type,
                                         gpointer data) {
  (void)buffer;

  if (!GST_META_TRANSFORM_IS_COPY(type)) {
    return FALSE;
  }
  const auto* copy = static_cast<GstMetaTransformCopy*>(data);
  if (copy && copy->region) {
    return FALSE;
  }

  const auto* src = reinterpret_cast<GstPylonMeta*>(meta);
  auto* dst = reinterpret_cast<GstPylonMeta*>(
      gst_buffer_add_meta(dest, GST_PYLON_META_INFO, NULL));
  if (!dst) {
    return FALSE;
  }

  dst->block_id = src->block_id;
  dst->image_number = src->image_number;
  dst->skipped_images = src->skipped_images;
  dst->offset = src->offset;
  dst->timestamp = src->timestamp;
  dst->stride = src->stride;
  gst_structure_free(dst->chunks);
  dst->chunks = gst_structure_copy(src->chunks);
  return TRUE;
}

GstPylonMeta* gst_buffer_get_pylon_meta(GstBuffer* buffer) {
  if (!buffer) {
    return NULL;
  }
  return reinterpret_cast<GstPylonMeta*>(
      gst_buffer_get_meta(buffer, GST_PYLON_META_API_TYPE));
}
