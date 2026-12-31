// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../posix/include/gesher/capture_policy.h"
#include <cstdint>
#include <array>
#include "loopback_relay.h"
namespace gesher::binder::desktop_media_wire {
constexpr uint32_t kMagic = 0x314d4447, kVersion = 2;
enum class Kind : uint32_t {
  kCamera = 1, kCapture = 2, kRender = 3, kNetworkEndpoint = 4,
  kFilesystem = 5, kRedeemFilesystemHandle = 6,
  kInspectFileSeals = 7,
  // NFC reader mode (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
  kNfc = 8,
  // The private system server's Windows clipboard (brokered_clipboard_wire.h):
  // info 1, no owner and no label; one connection at a time per system
  // server, which it closes after 30 s unused with no clipboard listener.
  kClipboard = 9,
  // The private system server's Windows WLAN operations (brokered_wifi_wire.h):
  // info 1, no owner and no label. Its AppContainer is denied WlanOpenHandle
  // even with wiFiControl, so the desktop-user host runs wlanapi.dll calls.
  kWifi = 10,
  // The private system server's Windows Bluetooth radio, its on/off state and
  // switch, and classic inquiries (compat/devices/brokered_bluetooth_radio_wire.h):
  // info 1, no owner and no label. Its AppContainer has no radio control and
  // BluetoothApis lists no radio there, so the desktop-user host runs
  // Windows.Devices.Radios' and BluetoothFindFirstDevice's calls.
  kBluetoothRadio = 11,
};
struct Request {
  uint32_t magic = kMagic, version = kVersion;
  Kind kind{};
  uint32_t info_only = 0;
  uint64_t data_handle = 0, policy_handle = 0, controls_handle = 0;
  uint32_t owner = 0, label_chars = 0;
  std::array<char16_t, 120> label{};
  std::array<uint8_t, SECURITY_MAX_SID_SIZE> package_sid{};
  loopback_relay::Endpoint endpoint{};
  uint32_t stream = 0, acquired = 0;
};
struct Reply {
  // Only kInspectFileSeals uses reserved, for its scalar EA seal bits. Every
  // other operation requires zero; inspection never returns a native handle.
  uint32_t magic = kMagic, version = kVersion, status = 0, reserved = 0;
  uint64_t process_handle = 0;
};
enum class Check : uint32_t { kLive = 1, kMicrophone, kCameraStart, kCameraCheck, kCameraFinish, kSessionVolume,
  kNfcStart, kNfcCheck, kNfcFinish };
struct Policy {
  uint32_t magic = kMagic;
  Check check{};
  capture_policy::Attribution attribution{};
  int32_t stream = 0;
  float volume = 0;
  uint32_t muted = 0;
};
}
