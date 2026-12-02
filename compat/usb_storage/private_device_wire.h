// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "private_device_control.h"
#include "protected_runtime_wire.h"
namespace gesher::usb_storage::private_device_wire {
inline constexpr uint32_t kMagic = 0x31504447; // GDP1
inline constexpr uint32_t kVersion = 3;
struct Request {
  uint32_t magic = kMagic, version = kVersion;
  PrivateDeviceOperation operation{};
  uint32_t count = 0, payload_bytes = 0, reserved = 0;
};
struct Reply {
  uint32_t magic = kMagic, version = kVersion;
  uint32_t status = 0, output_bytes = 0;
};
inline bool Valid(PrivateDeviceOperation op, size_t count) {
  switch (op) {
    case PrivateDeviceOperation::kEnsureDevice:
    case PrivateDeviceOperation::kStatus:
    case PrivateDeviceOperation::kList:
    case PrivateDeviceOperation::kShutdown: return count == 0;
    case PrivateDeviceOperation::kReserveUsbSession: return count == 0;
    case PrivateDeviceOperation::kPublicShell: return count <= 1;
    case PrivateDeviceOperation::kInstall: return count >= 1 && count <= 128;
    case PrivateDeviceOperation::kCommand: return count >= 1 && count <= 128;
    case PrivateDeviceOperation::kLaunch: return count >= 1 && count <= 32;
    case PrivateDeviceOperation::kUninstall:
    case PrivateDeviceOperation::kClearData: return count == 1;
    case PrivateDeviceOperation::kBackup: return count == 2;
  }
  return false;
}
inline bool Sensitive(PrivateDeviceOperation op) {
  return op == PrivateDeviceOperation::kUninstall || op == PrivateDeviceOperation::kClearData ||
      op == PrivateDeviceOperation::kBackup || op == PrivateDeviceOperation::kCommand ||
      op == PrivateDeviceOperation::kReserveUsbSession;
}
}  // namespace gesher::usb_storage::private_device_wire
