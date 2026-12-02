// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
namespace gesher::usb_storage {
// Public certificates and proxy configuration only. No credentials, private
// keys or desktop token are published to an Android process.
class DesktopResources {
 public:
  static DWORD Create(HANDLE verified_wts_token, const std::wstring& desktop_profile,
      const std::wstring& private_data, const std::wstring& runtime, PSID runtime_capability,
      std::unique_ptr<DesktopResources>* result);
  ~DesktopResources();
  const std::wstring& directory() const { return directory_; }
  DWORD RefreshNow() { std::lock_guard lock(refresh_mutex_); return Refresh(); }
 private:
  DesktopResources() = default;
  DWORD Refresh();
  DWORD LocaleSnapshot(std::string* output);
  DWORD Write(const std::wstring& name, const std::string& bytes);
  HANDLE token_ = nullptr, stop_ = nullptr;
  std::vector<HANDLE> directories_;
  std::wstring sid_, directory_, desktop_profile_, data_, runtime_;
  std::thread worker_;
  uint64_t generation_ = 0;
  std::mutex refresh_mutex_;
};
}
