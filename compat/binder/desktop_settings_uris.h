// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Fixed Windows Settings URIs that SettingsIntents (plus notification and
// location settings) may open through the protected desktop bridge.
// Exact match only: no query strings, suffixes or case folding.
#pragma once

#include <string_view>

namespace gesher::binder::desktop_settings {

inline constexpr std::wstring_view kAllowedWindowsSettingsUris[] = {
    L"ms-settings:about",
    L"ms-settings:batterysaver",
    L"ms-settings:batterysaver-usagedetails",
    L"ms-settings:bluetooth",
    L"ms-settings:datausage",
    L"ms-settings:dateandtime",
    L"ms-settings:display",
    L"ms-settings:easeofaccess",
    L"ms-settings:easeofaccess-closedcaptioning",
    L"ms-settings:network-airplanemode",
    L"ms-settings:network-status",
    L"ms-settings:network-vpn",
    L"ms-settings:network-wifi",
    L"ms-settings:nightlight",
    L"ms-settings:notifications",
    L"ms-settings:printers",
    L"ms-settings:privacy",
    L"ms-settings:privacy-location",
    L"ms-settings:project",
    L"ms-settings:quiethours",
    L"ms-settings:regionlanguage",
    L"ms-settings:signinoptions",
    L"ms-settings:sound",
    L"ms-settings:storagesense",
    L"ms-settings:typing",
    L"ms-settings:windowsupdate",
};

inline bool IsAllowedWindowsSettingsUri(std::wstring_view uri) {
  for (std::wstring_view allowed : kAllowedWindowsSettingsUris) {
    if (uri == allowed)
      return true;
  }
  return false;
}

}  // namespace gesher::binder::desktop_settings
