// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>

#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace gesher::canonical_file_name {

// A lowbox can query a held file's normalized volume-relative name while the
// DOS-device query in GetFinalPathNameByHandleW is denied. A drive from the
// original lookup is only a candidate: reopening it with this token must prove
// the complete file identity. Never infer a drive from a volume-relative name.
inline bool RevalidatedDosName(HANDLE file, const std::wstring& original,
                               std::wstring* result) {
  if (original.size() >= 32768) return false;
  // MapPath uses extended DOS names for long paths and root-relative names
  // for the current drive. Resolve that drive through Windows; relative names,
  // UNC and other device namespaces are never suitable hints.
  const std::wstring input = original.starts_with(L"\\\\?\\") ? original.substr(4) : original;
  const auto slash = [](wchar_t ch) { return ch == L'\\' || ch == L'/'; };
  const bool drive_absolute = input.size() >= 3 && input[1] == L':' && slash(input[2]) &&
      ((input[0] >= L'A' && input[0] <= L'Z') || (input[0] >= L'a' && input[0] <= L'z'));
  const bool drive_rooted = input.size() >= 1 && slash(input[0]) &&
      (input.size() == 1 || !slash(input[1]));
  if (!drive_absolute && !drive_rooted) return false;
  std::wstring absolute(32768, L'\0');
  const DWORD full = GetFullPathNameW(input.c_str(), 32768, absolute.data(), nullptr);
  if (full < 3 || full >= 32768 || absolute[1] != L':' || absolute[2] != L'\\' ||
      !((absolute[0] >= L'A' && absolute[0] <= L'Z') ||
        (absolute[0] >= L'a' && absolute[0] <= L'z'))) return false;
  std::wstring relative(32768, L'\0');
  const DWORD length = GetFinalPathNameByHandleW(file, relative.data(), 32768,
      FILE_NAME_NORMALIZED | VOLUME_NAME_NONE);
  if (length == 0 || length >= 32768 || relative[0] != L'\\' ||
      (length > 1 && relative[1] == L'\\') || length + 6 >= 32768) return false;
  std::wstring candidate(absolute.data(), 2);
  candidate.append(relative.data(), length);
  const std::wstring open_name = L"\\\\?\\" + candidate;
  HANDLE reopened = CreateFileW(open_name.c_str(), 0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (reopened == INVALID_HANDLE_VALUE) return false;
  FILE_ID_INFO held{}, checked{};
  FILE_ATTRIBUTE_TAG_INFO attributes{};
  const bool same = GetFileInformationByHandleEx(reopened, FileAttributeTagInfo,
          &attributes, sizeof(attributes)) &&
      (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
      GetFileInformationByHandleEx(file, FileIdInfo, &held, sizeof(held)) &&
      GetFileInformationByHandleEx(reopened, FileIdInfo, &checked, sizeof(checked)) &&
      held.VolumeSerialNumber == checked.VolumeSerialNumber &&
      std::memcmp(held.FileId.Identifier, checked.FileId.Identifier,
                  sizeof(held.FileId.Identifier)) == 0;
  CloseHandle(reopened);
  if (same) *result = std::move(candidate);
  return same;
}

// The ordinary DOS-device enumeration may be unavailable in a lowbox, so a
// mapped file's NT name cannot always be turned into a path by lookup.
// A file this process already holds under a DOS name does prove one pair:
// RevalidatedDosName reopens drive + normalized volume-relative name and
// requires the same file identity, and the same handle's own NT name, minus
// that same relative name, is the volume's device. The pair is published only
// when every step holds; a reparse, a different volume or a refused query
// proves nothing and leaves the outputs untouched.
inline bool ProvenVolumeDrive(HANDLE file, const std::wstring& original,
                              std::wstring* device, std::wstring* drive) {
  std::wstring dos;
  if (!RevalidatedDosName(file, original, &dos) || dos.size() <= 2) return false;
  const std::wstring_view relative = std::wstring_view(dos).substr(2);
  std::wstring nt(32768, L'\0');
  const DWORD length = GetFinalPathNameByHandleW(file, nt.data(), 32768,
      FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
  if (length == 0 || length >= 32768) return false;
  nt.resize(length);
  if (nt.size() <= relative.size() || !std::wstring_view(nt).ends_with(relative)) return false;
  nt.resize(nt.size() - relative.size());
  constexpr std::wstring_view kDevice = L"\\Device\\";
  if (!nt.starts_with(kDevice) || nt.size() == kDevice.size() ||
      nt.find(L'\\', kDevice.size()) != std::wstring::npos) return false;
  *device = std::move(nt);
  *drive = dos.substr(0, 2);
  return true;
}

// The same proof for a file or directory named by a DOS path this process
// already uses (its executable, its own data directory).
inline bool ProvenVolumeDriveForPath(const std::wstring& path, std::wstring* device,
                                     std::wstring* drive) {
  if (path.empty() || path.size() >= 32768) return false;
  std::wstring open_name = path;
  if (!open_name.starts_with(L"\\\\?\\")) {
    for (wchar_t& ch : open_name) if (ch == L'/') ch = L'\\';
    open_name.insert(0, L"\\\\?\\");
  }
  HANDLE file = CreateFileW(open_name.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const bool proven = ProvenVolumeDrive(file, path, device, drive);
  CloseHandle(file);
  return proven;
}

}  // namespace gesher::canonical_file_name
