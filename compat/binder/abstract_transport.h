// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Where the protected broker's abstract AF_UNIX transports live (#733,
// abstract_native.h): one short directory per environment, directly in the
// protected data parent (%ProgramData%\Gesher Protected Android), named by a
// hash of the environment's data root. The protected session creates it for
// the broker (SYSTEM owner; SYSTEM, Administrators and the broker's account
// only) and passes it to binderd on its command line. It is never a guest's
// TEMP: the environment's data root carries the desktop user's SID and the
// profile hash, so a transport there would not fit sun_path, and the
// system_server's AppContainer owns its TEMP.
//
// A transport file is <directory>\<broker pid, 8 hex digits>-<16 random hex
// digits>, and sun_path holds at most 107 bytes and its NUL.
//
// Portable on purpose: no Windows calls, so a host test checks the lengths on
// any compiler (tests/native/abstract_names_test.cc) and the session and the
// broker build the same names.

#include <cstddef>
#include <string>
#include <string_view>

namespace gesher::abstract_transport {

// sun_path, NUL included.
inline constexpr size_t kPathBytes = 108;
// The broker's process id in a transport's leaf, and its '-'.
inline constexpr size_t kPidDigits = 8;
// Random hexadecimal digits of a transport's leaf.
inline constexpr size_t kLeafDigits = 16;
// Hexadecimal digits of the environment's hash in the directory's name.
inline constexpr size_t kHashDigits = 16;
inline constexpr std::wstring_view kStem = L"abstract-";
// The protected parent, as %ProgramData% is by default.
inline constexpr std::wstring_view kDefaultParent = L"C:\\ProgramData\\Gesher Protected Android";

// Bytes of a transport file's path in `directory_bytes` long a directory,
// without the NUL.
constexpr size_t TransportBytes(size_t directory_bytes) {
  return directory_bytes + 1 + kPidDigits + 1 + kLeafDigits;
}

// Whether every transport in such a directory fits sun_path with its NUL.
constexpr bool Fits(size_t directory_bytes) { return TransportBytes(directory_bytes) < kPathBytes; }

// The longest directory whose transports fit.
inline constexpr size_t kMaxDirectoryBytes = kPathBytes - 1 - TransportBytes(0);

// The environment's transport directory: `parent`\abstract-<the first 16
// digits of `environment_hash`> (a lowercase hexadecimal digest of the
// environment's data root). Empty if the digest is not one.
inline std::wstring Directory(std::wstring_view parent, std::wstring_view environment_hash) {
  if (parent.empty() || environment_hash.size() < kHashDigits) return {};
  for (const wchar_t c : environment_hash.substr(0, kHashDigits)) {
    if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return {};
  }
  std::wstring directory(parent);
  while (!directory.empty() && (directory.back() == L'\\' || directory.back() == L'/')) directory.pop_back();
  if (directory.empty()) return {};
  directory += L'\\';
  directory += kStem;
  directory += environment_hash.substr(0, kHashDigits);
  return directory;
}

// Why a transport directory cannot serve, or null. The broker binds by
// narrow (ANSI) name, so only printable ASCII is taken, and every transport
// must fit sun_path.
inline const char* PathProblem(std::string_view directory) {
  if (directory.empty()) return "no transport directory was given";
  for (const char c : directory) {
    if (c < 0x20 || c > 0x7e) return "the transport directory's path is not printable ASCII";
  }
  if (!Fits(directory.size())) return "a transport's path in the directory would not fit sun_path";
  return nullptr;
}

}  // namespace gesher::abstract_transport
