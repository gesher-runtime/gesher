// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace gesher {

// The extended-length (\\?\) spelling of an absolute Win32 path, for file-system
// API calls on paths the native authority builds: the protected root
// (C:\ProgramData\Gesher Protected Android\<SID>\desktop-<hash>) leaves fewer
// than 100 characters for an application's names before MAX_PATH. Without the
// prefix, CreateFileW, CreateDirectoryW (MAX_PATH - 12) and the rest fail with
// ERROR_PATH_NOT_FOUND unless the executable is long-path aware AND the PC has
// LongPathsEnabled; with it, they accept up to 32767 characters on any PC.
//
// The \\?\ form skips Win32's path normalization, so the path is first
// normalized exactly as the unprefixed call would have done (GetFullPathNameW:
// '/' separators, repeated separators, '.' and '..', trailing dots and spaces),
// and then names the same object:
//   C:\dir\file          -> \\?\C:\dir\file
//   C:/dir//file         -> \\?\C:\dir\file
//   \\server\share\file  -> \\?\UNC\server\share\file
// Left unchanged, since there is nothing to lengthen or no absolute meaning to
// keep: an empty string, a path already in \\?\ or \??\ form, a device path
// (\\.\pipe\..., NUL), and relative, drive-relative (C:file) or rooted (\file)
// paths. A name the unprefixed call would treat as a DOS device (C:\dir\NUL)
// keeps its \\.\ device form. Only for file-system calls: CreateProcessW's
// application name and current directory, SetCurrentDirectoryW, LoadLibrary and
// the shell do not accept \\?\ paths; and never in comparisons or in values
// passed on to applications (environment, command lines).
inline std::wstring ExtendedLengthPath(std::wstring_view path) {
  if (path.empty() || path.starts_with(L"\\\\?\\") || path.starts_with(L"\\??\\")) return std::wstring(path);
  std::wstring input(path);
  for (wchar_t& c : input) {
    if (c == L'/') c = L'\\';
  }
  // A device path (\\.\), or \\?\ spelled with '/' (\\?\ only takes '\'): as is.
  if (input.starts_with(L"\\\\.\\") || input.starts_with(L"\\\\?\\")) return std::wstring(path);
  const bool drive_absolute = input.size() >= 3 &&
      ((input[0] >= L'A' && input[0] <= L'Z') || (input[0] >= L'a' && input[0] <= L'z')) &&
      input[1] == L':' && input[2] == L'\\';
  const bool unc = input.size() > 2 && input.starts_with(L"\\\\") && input[2] != L'\\';
  if (!drive_absolute && !unc) return std::wstring(path);
  DWORD size = GetFullPathNameW(input.c_str(), 0, nullptr, nullptr);
  if (size == 0) return std::wstring(path);
  std::wstring full(size, L'\0');
  size = GetFullPathNameW(input.c_str(), size, full.data(), nullptr);
  if (size == 0 || size >= full.size()) return std::wstring(path);
  full.resize(size);
  if (full.starts_with(L"\\\\?\\") || full.starts_with(L"\\\\.\\")) return full;
  if (full.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + full.substr(2);
  if (full.size() >= 3 && full[1] == L':' && full[2] == L'\\') return L"\\\\?\\" + full;
  return std::wstring(path);
}

}  // namespace gesher
