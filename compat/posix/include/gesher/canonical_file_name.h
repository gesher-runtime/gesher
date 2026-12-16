// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>
#include <winternl.h>

#include <cstddef>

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

// Whitespace that ends a sscanf("%s") token, as native ART symbol resolvers
// read a /proc/self/maps pathname (ADR 0086).
inline constexpr wchar_t kTokenWhitespace[] = L" \t\r\n\v\f";

// The number of components of a drive-absolute DOS name ("X:\a\...\leaf")
// whose every component is an ordinary Win32 file name, or 0 for anything
// else: extended, UNC and device syntax, empty, "." and ".." components, a
// trailing dot or space (Win32 would strip it and name another file),
// wildcards (GetShortPathNameW looks names up by pattern), streams and
// control characters.
inline size_t DriveNameComponents(std::wstring_view name) {
  if (name.size() < 4 || name.size() >= 32768 - 4) return 0;
  const wchar_t drive = name[0];
  if (!((drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z')) ||
      name[1] != L':' || name[2] != L'\\') return 0;
  size_t count = 0;
  for (size_t start = 3;;) {
    size_t end = name.find(L'\\', start);
    if (end == std::wstring_view::npos) end = name.size();
    const std::wstring_view part = name.substr(start, end - start);
    if (part.empty() || part == L"." || part == L".." || part.back() == L'.' ||
        part.back() == L' ') return 0;
    for (const wchar_t ch : part) {
      if (ch < 0x20 || std::wstring_view(L"/:*?\"<>|").find(ch) != std::wstring_view::npos) return 0;
    }
    ++count;
    if (end == name.size()) return count;
    start = end + 1;
  }
}

// GetShortPathNameW of an existing name, in its two-call form. The process is
// not long-path aware, so a name beyond MAX_PATH is queried in extended syntax
// and the result is returned without it. The result is not validated here.
inline bool QueryShortPathName(const std::wstring& name, std::wstring* result,
                               DWORD* failure = nullptr) {
  if (failure) *failure = ERROR_INVALID_DATA;
  const bool extended = name.size() >= MAX_PATH;
  const std::wstring query = extended ? L"\\\\?\\" + name : name;
  const DWORD size = GetShortPathNameW(query.c_str(), nullptr, 0);
  if (size == 0) { if (failure) *failure = GetLastError(); return false; }
  if (size < 2 || size >= 32768) return false;
  std::wstring buffer(size, L'\0');
  const DWORD length = GetShortPathNameW(query.c_str(), buffer.data(), size);
  if (length == 0) { if (failure) *failure = GetLastError(); return false; }
  if (length >= size) return false;
  buffer.resize(length);
  if (extended && buffer.starts_with(L"\\\\?\\")) buffer.erase(0, 4);
  *result = std::move(buffer);
  return true;
}

// Query the existing 8.3 name of ONE held directory, without enumerating
// its parent (which GetShortPathNameW does). MS-FSCC 2.4.5 specifies class 21
// as FILE_NAME_INFORMATION, whose byte length excludes any NUL terminator.
// A zero-access open still has to succeed under this token. Unsupported file
// systems, missing aliases, metadata denial and reparses prove no alias.
inline bool DirectoryShortComponent(const std::wstring& name, std::wstring* result) {
  using Query = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, FILE_INFORMATION_CLASS);
  const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile")));
  if (!query) return false;
  const std::wstring open_name = L"\\\\?\\" + name;
  HANDLE directory = CreateFileW(open_name.c_str(), 0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (directory == INVALID_HANDLE_VALUE) return false;
  FILE_ATTRIBUTE_TAG_INFO tag{};
  struct AlternateName { ULONG bytes; wchar_t name[12]; } alternate{};
  IO_STATUS_BLOCK io{};
  const bool ordinary_directory = GetFileInformationByHandleEx(directory, FileAttributeTagInfo,
      &tag, sizeof(tag)) && (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
      (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
  const NTSTATUS status = ordinary_directory
      ? query(directory, &io, &alternate, sizeof(alternate), FileAlternateNameInformation)
      : static_cast<NTSTATUS>(0xC0000022L);
  CloseHandle(directory);
  constexpr size_t header = offsetof(AlternateName, name);
  if (status != 0 || io.Status != 0 || alternate.bytes == 0 ||
      alternate.bytes % sizeof(wchar_t) != 0 || alternate.bytes > sizeof(alternate.name) ||
      io.Information < header + alternate.bytes || io.Information > sizeof(alternate)) return false;
  std::wstring component(alternate.name, alternate.bytes / sizeof(wchar_t));
  // Reuse the ordinary-component validation; in particular this refuses an
  // absolute/relative path, stream, wildcard, NUL/control character or dot name.
  if (component.find_first_of(kTokenWhitespace) != std::wstring::npos ||
      DriveNameComponents(L"C:\\" + component) != 1) return false;
  *result = std::move(component);
  return true;
}

// Keep every whitespace-free component verbatim and query only the spaced
// directories themselves. The caller must still prove the final file's full
// identity before publishing this assembled path; an observed component alone
// does not prove that the path still names the mapped file.
inline bool ShortPrefixFromDirectoryHandles(const std::wstring& prefix, std::wstring* result) {
  std::wstring candidate = prefix.substr(0, 2);
  for (size_t start = 3; start < prefix.size();) {
    size_t end = prefix.find(L'\\', start);
    if (end == std::wstring::npos) end = prefix.size();
    std::wstring component = prefix.substr(start, end - start);
    if (component.find_first_of(kTokenWhitespace) != std::wstring::npos &&
        !DirectoryShortComponent(prefix.substr(0, end), &component)) return false;
    candidate += L'\\';
    candidate += component;
    start = end + 1;
  }
  *result = std::move(candidate);
  return true;
}

// Whether two validated drive-absolute names currently open the same file:
// both are opened for metadata only, without following a final reparse point;
// neither may be one, and the volume serial number and the complete 128-bit
// file ID must match.
inline bool SameFileByNames(const std::wstring& original, const std::wstring& candidate) {
  const auto open = [](const std::wstring& name) {
    const std::wstring open_name = L"\\\\?\\" + name;
    return CreateFileW(open_name.c_str(), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  };
  HANDLE first = open(original);
  if (first == INVALID_HANDLE_VALUE) return false;
  HANDLE second = open(candidate);
  if (second == INVALID_HANDLE_VALUE) {
    CloseHandle(first);
    return false;
  }
  FILE_ATTRIBUTE_TAG_INFO first_tag{}, second_tag{};
  FILE_ID_INFO first_id{}, second_id{};
  const bool same =
      GetFileInformationByHandleEx(first, FileAttributeTagInfo, &first_tag, sizeof(first_tag)) &&
      GetFileInformationByHandleEx(second, FileAttributeTagInfo, &second_tag, sizeof(second_tag)) &&
      (first_tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
      (second_tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
      GetFileInformationByHandleEx(first, FileIdInfo, &first_id, sizeof(first_id)) &&
      GetFileInformationByHandleEx(second, FileIdInfo, &second_id, sizeof(second_id)) &&
      first_id.VolumeSerialNumber == second_id.VolumeSerialNumber &&
      std::memcmp(first_id.FileId.Identifier, second_id.FileId.Identifier,
                  sizeof(first_id.FileId.Identifier)) == 0;
  CloseHandle(second);
  CloseHandle(first);
  return same;
}

// The existing 8.3 spelling of a mapped file's name, when one exists without
// whitespace, so that a maps pathname stays one sscanf("%s") token.
//
// Only the directories up to and including the last component that contains
// whitespace are shortened, by one GetShortPathNameW query of that prefix; the
// whitespace-free directories after it and the basename are appended
// unchanged (libdexfile.so must not become LIBDEX~1.SO). GetShortPathNameW
// looks a component up in its parent directory, so this query does not need
// to list the directories after the prefix, which a protected app may
// traverse but not list. If the prefix lookup itself is denied, querying the
// existing alternate names of just its spaced directories avoids parent
// enumeration too; no data or listing right is requested or granted.
//
// The candidate is published only if it is a well-formed drive-absolute name
// on the same drive with the same number of components, contains no
// whitespace, and opens the same file as the original (SameFileByNames). A
// whitespace basename, an unsupported or malformed name, a failed or
// oversized query and a volume without 8.3 names keep the original: no alias
// is ever constructed, and `result` is untouched on failure.
inline bool WhitespaceFreeShortName(const std::wstring& name, std::wstring* result) {
  const size_t components = DriveNameComponents(name);
  if (components < 2) return false;
  const size_t leaf = name.rfind(L'\\');
  if (name.find_first_of(kTokenWhitespace, leaf) != std::wstring::npos) return false;
  const size_t space = name.find_last_of(kTokenWhitespace, leaf);
  if (space == std::wstring::npos) return false;
  // The end of the last component containing whitespace; `leaf` bounds it.
  const size_t end = name.find(L'\\', space);
  std::wstring candidate;
  DWORD failure = ERROR_SUCCESS;
  if (!QueryShortPathName(name.substr(0, end), &candidate, &failure)) {
    // Only an access-denied lookup can use the held-component fallback.
    // Malformed/oversized answers are never rescued by a different path.
    if (failure != ERROR_ACCESS_DENIED ||
        !ShortPrefixFromDirectoryHandles(name.substr(0, end), &candidate)) return false;
  }
  candidate.append(name, end, std::wstring::npos);
  const auto upper = [](wchar_t ch) {
    return ch >= L'a' && ch <= L'z' ? static_cast<wchar_t>(ch - L'a' + L'A') : ch;
  };
  if (candidate == name || candidate.find_first_of(kTokenWhitespace) != std::wstring::npos ||
      DriveNameComponents(candidate) != components || upper(candidate[0]) != upper(name[0]) ||
      !SameFileByNames(name, candidate)) return false;
  *result = std::move(candidate);
  return true;
}

}  // namespace gesher::canonical_file_name
