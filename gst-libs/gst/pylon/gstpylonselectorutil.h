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

#include <gst/gst.h>
#include <gst/pylon/gstpylonincludes.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

inline constexpr std::size_t GST_PYLON_MAX_INT_SELECTOR_ENTRIES = 16;

inline bool gst_pylon_is_unsupported_selector(std::string_view feature_name) {
  return feature_name == "DeviceLinkSelector";
}

inline std::vector<std::string> gst_pylon_get_enum_entries(
    GenApi::IEnumeration* enum_node) {
  GenApi::NodeList_t enum_entries;
  std::vector<std::string> entry_names;

  g_return_val_if_fail(enum_node, entry_names);

  /* Calculate prefix length to strip */
  const auto prefix_str = std::string("EnumEntry_") +
                          enum_node->GetNode()->GetName().c_str() +
                          std::string("_");
  const auto prefix_len = prefix_str.length();

  /* Add enum values */
  enum_node->GetEntries(enum_entries);

  for (auto const& e : enum_entries) {
    if (!GenApi::IsImplemented(e)) {
      /* Skip all entries that don't exist on this device */
      continue;
    }
    auto enum_name = std::string(e->GetName());
    if (enum_name.size() >= prefix_len &&
        enum_name.compare(0, prefix_len, prefix_str) == 0) {
      entry_names.push_back(enum_name.substr(prefix_len));
    } else if (auto* entry = dynamic_cast<GenApi::IEnumEntry*>(e)) {
      entry_names.push_back(std::string(entry->GetSymbolic()));
    } else {
      entry_names.push_back(enum_name);
    }
  }

  return entry_names;
}

inline std::vector<std::string> gst_pylon_get_int_entries(
    GenApi::IInteger* int_node) {
  std::vector<std::string> entry_names;

  g_return_val_if_fail(int_node, entry_names);

  const int64_t min_val = int_node->GetMin();
  const int64_t max_val = int_node->GetMax();
  const int64_t inc_val = int_node->GetInc();
  if (inc_val <= 0 || min_val > max_val) {
    return entry_names;
  }

  for (int64_t i = min_val; i <= max_val; i += inc_val) {
    /* Limit integer based selectors to GST_PYLON_MAX_INT_SELECTOR_ENTRIES */
    if (entry_names.size() >= GST_PYLON_MAX_INT_SELECTOR_ENTRIES) {
      break;
    }
    entry_names.push_back(std::to_string(i));
    if (i > max_val - inc_val) {
      break;
    }
  }

  return entry_names;
}

inline std::vector<std::string> gst_pylon_process_selector_features(
    GenApi::INode* node, GenApi::INode** selector_node) {
  std::vector<std::string> enum_values;
  std::string error_msg;

  g_return_val_if_fail(node, enum_values);
  g_return_val_if_fail(selector_node, enum_values);

  auto sel_node = dynamic_cast<GenApi::ISelector*>(node);
  if (!sel_node) {
    std::string msg = std::string(node->GetName()) + " is an invalid node";
    throw Pylon::GenericException(msg.c_str(), __FILE__, __LINE__);
  }

  GenApi::FeatureList_t selectors;
  bool is_direct_feature = false;

  sel_node->GetSelectingFeatures(selectors);

  /* At the time being features with multiple selectors are not supported */
  const guint max_selectors = 1;
  if (selectors.size() > max_selectors) {
    error_msg = "\"" + std::string(node->GetDisplayName()) + "\"" +
                " has more than " + std::to_string(max_selectors) +
                " selectors, ignoring!";
    throw Pylon::GenericException(error_msg.c_str(), __FILE__, __LINE__);
  }

  /* If the feature has no selectors then it is a "direct" feature, it does
   * not depend on any other selector
   */
  if (selectors.empty()) {
    is_direct_feature = true;
  } else {
    /* If the selector is in negative list it is a "direct" feature and
     * selector is ignored  */
    auto selector = selectors.at(0);
    is_direct_feature |= gst_pylon_is_unsupported_selector(
        selector->GetNode()->GetName().c_str());
  }

  if (is_direct_feature) {
    enum_values.push_back("direct-feature");
    return enum_values;
  }

  auto selector = selectors.at(0);
  *selector_node = selector->GetNode();

  const gint selector_type = (*selector_node)->GetPrincipalInterfaceType();
  switch (selector_type) {
    case GenApi::intfIEnumeration:
      enum_values = gst_pylon_get_enum_entries(
          dynamic_cast<GenApi::IEnumeration*>(selector));
      break;
    case GenApi::intfIInteger:
      enum_values =
          gst_pylon_get_int_entries(dynamic_cast<GenApi::IInteger*>(selector));
      break;
    default:
      error_msg = "Selector \"" + std::string((*selector_node)->GetName()) +
                  "\"" + " is of invalid type " +
                  std::to_string(selector_type) + ", ignoring feature " + "\"" +
                  std::string(node->GetDisplayName()) + "\"";
      throw Pylon::GenericException(error_msg.c_str(), __FILE__, __LINE__);
  }

  return enum_values;
}
