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

// Whether `name`, one entry of the protected parent, is a transport
// directory's name as Directory builds it: abstract-<16 lowercase hex
// digits>. The parent's other entries are the desktop users' <SID>
// directories, which never match; whoever lists the parent (uninstall's
// cleanup, a repair, a test) tells the two apart by this alone.
constexpr bool IsDirectoryName(std::wstring_view name) {
  if (name.size() != kStem.size() + kHashDigits || name.substr(0, kStem.size()) != kStem) return false;
  for (const wchar_t c : name.substr(kStem.size())) {
    if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return false;
  }
  return true;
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

// --- the protected session's preparation of the directory -----------------
//
// The directory only ever holds transport files, which live as long as their
// broker, so a directory the session cannot use never stops the device:
//
//   1. make it (create or validate it as a protected root, grant the broker,
//      then check it exactly as binderd will, abstract_transport_windows.h
//      Problem);
//   2. if that fails, remove it and everything in it, never following a link
//      (Remove); a link in or at its place, or a removal that fails, makes the
//      names unavailable;
//   3. make it once more; if that fails too, the names are unavailable.
//
// Unavailable means binderd starts without --abstract-transport, and binds
// and connects of abstract names fail with EOPNOTSUPP, as they do whenever
// binderd has no transport directory. A directory that failed a check is
// never passed to binderd.

// The stages of the session's startup record for steps 2 and 3 (step 1's are
// the session's own: data.abstract-transport.validate, .grant and .verify).
inline constexpr const char* kResetStage = "data.abstract-transport.reset";
inline constexpr const char* kLinkStage = "data.abstract-transport.link";

// What the preparation did. Stages are fixed literals; statuses are Win32
// errors, 0 for none.
struct Preparation {
  // Pass the directory to binderd. Only true after a make that succeeded.
  bool available = false;
  // The first make failed, and the directory was removed and made again.
  bool recreated = false;
  // The first make's failure: its stage and status (null and 0 if none).
  const char* refused_stage = nullptr;
  unsigned long refused_status = 0;
  // Why the names are unavailable: the step that failed after the refusal
  // (kLinkStage, kResetStage or the second make's stage) and its status.
  const char* unavailable_stage = nullptr;
  unsigned long unavailable_status = 0;
};

// make(bool again, const char** stage): 0 once the directory is made and
// checked, or the failing step's nonzero status, with *stage that step's
// literal; `again` is false for the first make and true after a removal.
// remove(bool* link): 0 once nothing is left at the directory's path, or a
// nonzero status, with *link true if it stopped at a link.
template <typename MakeStep, typename RemoveStep>
Preparation PrepareDirectory(MakeStep&& make, RemoveStep&& remove) {
  Preparation result;
  const char* stage = nullptr;
  unsigned long status = make(false, &stage);
  if (status == 0) {
    result.available = true;
    return result;
  }
  result.refused_stage = stage;
  result.refused_status = status;
  bool link = false;
  status = remove(&link);
  if (status != 0) {
    result.unavailable_stage = link ? kLinkStage : kResetStage;
    result.unavailable_status = status;
    return result;
  }
  stage = nullptr;
  status = make(true, &stage);
  if (status != 0) {
    result.unavailable_stage = stage;
    result.unavailable_status = status;
    return result;
  }
  result.available = true;
  result.recreated = true;
  return result;
}

}  // namespace gesher::abstract_transport
