// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

// Test-only API failure/identity boundaries. Successful observations and both
// compared file identities come from real, separately opened Windows files.
namespace {
bool deny_reopen = false;
bool deny_identity = false;
HANDLE substitute = INVALID_HANDLE_VALUE;
int nt_name_fault = 0;
HANDLE OpenCandidate(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                     DWORD disposition, DWORD flags, HANDLE model) {
  if (deny_reopen) { SetLastError(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
  if (substitute != INVALID_HANDLE_VALUE) {
    HANDLE duplicate = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), substitute, GetCurrentProcess(), &duplicate,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) return INVALID_HANDLE_VALUE;
    return duplicate;
  }
  return CreateFileW(name, access, share, security, disposition, flags, model);
}
BOOL QueryInformation(HANDLE file, FILE_INFO_BY_HANDLE_CLASS type, LPVOID result, DWORD size) {
  if (deny_identity && type == FileIdInfo) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
  return GetFileInformationByHandleEx(file, type, result, size);
}
DWORD QueryFinalName(HANDLE file, LPWSTR result, DWORD size, DWORD flags) {
  const DWORD length = GetFinalPathNameByHandleW(file, result, size, flags);
  if ((flags & 7) != VOLUME_NAME_NT || !nt_name_fault || !length || length >= size) return length;
  if (nt_name_fault == 3) return size;
  std::wstring altered(result, length);
  if (nt_name_fault == 1) altered += L".different";
  else altered.insert(8, L"nested\\");
  if (altered.size() >= size) return static_cast<DWORD>(altered.size() + 1);
  std::memcpy(result, altered.c_str(), (altered.size() + 1) * sizeof(wchar_t));
  return static_cast<DWORD>(altered.size());
}
}  // namespace

#define GetFinalPathNameByHandleW QueryFinalName
#define CreateFileW OpenCandidate
#define GetFileInformationByHandleEx QueryInformation
#include <gesher/canonical_file_name.h>
#undef GetFinalPathNameByHandleW
#undef GetFileInformationByHandleEx
#undef CreateFileW

int wmain(int argc, wchar_t** argv) {
  if (argc != 2 && argc != 3) return 2;
  const std::wstring parent = std::wstring(argv[1]) + L"\\CanonicalParent";
  const std::wstring leaf = parent + L"\\CanonicalLeaf.txt";
  const std::wstring other = parent + L"\\Other.txt";
  if (!CreateDirectoryW(parent.c_str(), nullptr)) return 3;
  HANDLE first = CreateFileW(leaf.c_str(), GENERIC_READ | GENERIC_WRITE, 7, nullptr,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  HANDLE second = CreateFileW(other.c_str(), GENERIC_READ | GENERIC_WRITE, 7, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (first == INVALID_HANDLE_VALUE || second == INVALID_HANDLE_VALUE) return 4;
  unsigned checks = 0, failures = 0;
  auto check = [&](bool ok, const char* text) {
    ++checks; if (!ok) ++failures;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", text);
  };
  std::wstring name;
  std::wstring alias = std::wstring(argv[1]) + L"\\canonicalparent\\canonicalleaf.TXT";
  check(gesher::canonical_file_name::RevalidatedDosName(first, alias, &name) && name == leaf,
        "real parent and leaf case restored with full identity");
  check(gesher::canonical_file_name::RevalidatedDosName(first, L"\\\\?\\" + alias, &name) && name == leaf,
        "production MapPath extended DOS hint restores real casing");
  check(gesher::canonical_file_name::RevalidatedDosName(first, alias.substr(2), &name) && name == leaf,
        "production MapPath current-drive rooted hint restores real casing");
  const std::wstring long_parent = parent + L"\\" + std::wstring(120, L'a');
  const std::wstring long_child = long_parent + L"\\" + std::wstring(120, L'b');
  const std::wstring long_leaf = long_child + L"\\LongLeaf.txt";
  const std::wstring extended_parent = L"\\\\?\\" + long_parent;
  const std::wstring extended_child = L"\\\\?\\" + long_child;
  const std::wstring extended_leaf = L"\\\\?\\" + long_leaf;
  const bool parents_created = CreateDirectoryW(extended_parent.c_str(), nullptr) &&
                               CreateDirectoryW(extended_child.c_str(), nullptr);
  HANDLE long_file = parents_created ? CreateFileW(extended_leaf.c_str(), GENERIC_READ, 7, nullptr,
      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr) : INVALID_HANDLE_VALUE;
  check(long_file != INVALID_HANDLE_VALUE && long_leaf.size() > MAX_PATH &&
        gesher::canonical_file_name::RevalidatedDosName(long_file, extended_leaf, &name) && name == long_leaf,
        "actual path longer than MAX_PATH reopens with extended DOS syntax");
  if (long_file != INVALID_HANDLE_VALUE) CloseHandle(long_file);
  check(DeleteFileW(extended_leaf.c_str()) && RemoveDirectoryW(extended_child.c_str()) &&
        RemoveDirectoryW(extended_parent.c_str()), "owned long-path file and parents removed");
  if (argc == 3) {
    const std::wstring substituted = std::wstring(argv[2]) + L"\\CanonicalParent\\CanonicalLeaf.txt";
    HANDLE via_subst = CreateFileW(substituted.c_str(), 0, 7, nullptr, OPEN_EXISTING, 0, nullptr);
    name = L"unchanged";
    check(via_subst != INVALID_HANDLE_VALUE &&
          !gesher::canonical_file_name::RevalidatedDosName(via_subst, substituted, &name) &&
          name == L"unchanged", "SUBST drive cannot publish an unverified volume projection");
    if (via_subst != INVALID_HANDLE_VALUE) CloseHandle(via_subst);
  }
  wchar_t short_name[32768];
  const DWORD short_size = GetShortPathNameW(leaf.c_str(), short_name, 32768);
  if (short_size && short_size < 32768 && leaf != short_name) {
    check(gesher::canonical_file_name::RevalidatedDosName(first, short_name, &name) && name == leaf,
          "real existing 8.3 alias expands to canonical name");
  } else std::puts("UNAVAILABLE 8.3 aliases are not enabled for this owned file");
  for (const auto* invalid : {L"relative", L"C:relative", L"\\\\server\\share\\file",
                            L"\\\\?\\UNC\\server\\share\\file", L"\\\\.\\C:\\file"}) {
    name = L"unchanged";
    check(!gesher::canonical_file_name::RevalidatedDosName(first, invalid, &name) && name == L"unchanged",
          "unsupported original hint fails without publishing a name");
  }
  deny_reopen = true;
  check(!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
        "current-token metadata reopen denial fails closed");
  deny_reopen = false;
  deny_identity = true;
  check(!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
        "unsupported full identity fails closed");
  deny_identity = false;
  substitute = second;
  check(!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
        "different real file identity is rejected");
  substitute = INVALID_HANDLE_VALUE;
  const std::wstring link = parent + L"\\Link.txt";
  if (CreateSymbolicLinkW(link.c_str(), leaf.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
    HANDLE reparse = CreateFileW(link.c_str(), 0, 7, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    substitute = reparse;
    check(reparse != INVALID_HANDLE_VALUE &&
          !gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
          "a real final reparse object cannot substitute for the held file");
    substitute = INVALID_HANDLE_VALUE;
    if (reparse != INVALID_HANDLE_VALUE) CloseHandle(reparse);
    check(DeleteFileW(link.c_str()) != FALSE, "owned symbolic link removed");
  } else std::puts("UNAVAILABLE unprivileged symbolic-link creation is not enabled");
  // A volume device proven from a file this process holds under a DOS name
  // (what the protected /proc/self/maps uses where QueryDosDeviceW fails).
  // Outside a lowbox the real DOS-device table is the independent witness.
  const auto same_device = [](const std::wstring& device, const std::wstring& drive) {
    wchar_t target[MAX_PATH];
    if (QueryDosDeviceW(drive.c_str(), target, MAX_PATH) == 0) return false;
    return _wcsicmp(target, device.c_str()) == 0;
  };
  std::wstring device, drive;
  check(gesher::canonical_file_name::ProvenVolumeDrive(first, leaf, &device, &drive) &&
        drive == leaf.substr(0, 2) && device.starts_with(L"\\Device\\") &&
        device.find(L'\\', 8) == std::wstring::npos && same_device(device, drive),
        "held file proves the real volume device and its drive");
  device.clear(); drive.clear();
  check(gesher::canonical_file_name::ProvenVolumeDriveForPath(parent, &device, &drive) &&
        drive == parent.substr(0, 2) && same_device(device, drive),
        "an owned directory named by its DOS path proves the same pair");
  wchar_t executable[32768];
  const DWORD executable_length = GetModuleFileNameW(nullptr, executable, 32768);
  device.clear(); drive.clear();
  check(executable_length != 0 && executable_length < 32768 &&
        gesher::canonical_file_name::ProvenVolumeDriveForPath(
            std::wstring(executable, executable_length), &device, &drive) &&
        same_device(device, drive), "the running executable proves its real volume device");
  std::wstring unchanged_device = L"unchanged device", unchanged_drive = L"unchanged drive";
  const auto unproven = [&](bool result) {
    return !result && unchanged_device == L"unchanged device" &&
           unchanged_drive == L"unchanged drive";
  };
  check(unproven(gesher::canonical_file_name::ProvenVolumeDriveForPath(
            parent + L"\\DoesNotExist", &unchanged_device, &unchanged_drive)),
        "a missing anchor proves no volume");
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, L"relative", &unchanged_device, &unchanged_drive)),
        "an unsupported anchor name proves no volume");
  deny_reopen = true;
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, leaf, &unchanged_device, &unchanged_drive)),
        "a refused metadata reopen proves no volume");
  check(unproven(gesher::canonical_file_name::ProvenVolumeDriveForPath(
            leaf, &unchanged_device, &unchanged_drive)),
        "a refused anchor open proves no volume");
  deny_reopen = false;
  deny_identity = true;
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, leaf, &unchanged_device, &unchanged_drive)),
        "an unsupported file identity proves no volume");
  deny_identity = false;
  substitute = second;
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, leaf, &unchanged_device, &unchanged_drive)),
        "a different real file at the drive name proves no volume");
  substitute = INVALID_HANDLE_VALUE;
  for (int fault : {1, 2, 3}) {
    nt_name_fault = fault;
    check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
              first, leaf, &unchanged_device, &unchanged_drive)),
          "mismatched suffix, nested device and oversized NT name publish no pair");
  }
  nt_name_fault = 0;
  DWORD before = 0, after = 0;
  const bool measured = GetProcessHandleCount(GetCurrentProcess(), &before) != FALSE;
  for (int index = 0; index != 256; ++index) {
    if (!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name)) ++failures;
  }
  for (int index = 0; index != 64; ++index) {
    if (!gesher::canonical_file_name::ProvenVolumeDriveForPath(parent, &device, &drive)) ++failures;
  }
  check(measured && GetProcessHandleCount(GetCurrentProcess(), &after) && before == after,
        "256 metadata reopen and 64 volume proofs leak no kernel handles");
  CloseHandle(first);
  CloseHandle(second);
  check(DeleteFileW(leaf.c_str()) && DeleteFileW(other.c_str()) && RemoveDirectoryW(parent.c_str()),
        "all owned files and directory closed and removed");
  std::printf("canonical file name: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
