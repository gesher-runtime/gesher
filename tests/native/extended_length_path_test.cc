// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Issue #906: names under the protected root beyond MAX_PATH. Checks the
// extended-length spelling itself, then real Windows file operations on a
// disposable tree whose paths exceed MAX_PATH, through the production helpers
// that open such names (the owner marker pin, the storage-policy grant and the
// storage-object DACL update). No service, token or profile is involved.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "../../compat/framework/extended_length_path.h"
#include "../../compat/framework/app_container.h"
#include "../../compat/usb_storage/protected_owner_marker.h"
#include "../../compat/usb_storage/protected_storage_policy.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {
constexpr size_t kMaxPath = MAX_PATH;
int failures = 0;
void Check(bool condition, const char* what) {
  if (!condition) {
    ++failures;
    std::fprintf(stderr, "FAIL %s (Win32=%lu)\n", what, GetLastError());
  }
}
bool Equal(const std::wstring& actual, const std::wstring& expected) { return actual == expected; }
bool SameIgnoringCase(const std::wstring& first, const std::wstring& second) {
  return CompareStringOrdinal(first.c_str(), -1, second.c_str(), -1, TRUE) == CSTR_EQUAL;
}
bool UnderWine() {
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  return ntdll && GetProcAddress(ntdll, "wine_get_version");
}

void Spelling() {
  using gesher::ExtendedLengthPath;
  Check(ExtendedLengthPath(L"").empty(), "empty path stays empty");
  Check(Equal(ExtendedLengthPath(L"C:\\dir\\file"), L"\\\\?\\C:\\dir\\file"), "drive path gains the prefix");
  Check(Equal(ExtendedLengthPath(L"C:/dir//sub/file"), L"\\\\?\\C:\\dir\\sub\\file"),
        "forward and repeated separators are normalized first");
  Check(Equal(ExtendedLengthPath(L"C:\\dir\\.\\sub\\..\\file"), L"\\\\?\\C:\\dir\\file"),
        "dot components are resolved as the unprefixed call would");
  Check(Equal(ExtendedLengthPath(L"C:\\dir\\file. "), L"\\\\?\\C:\\dir\\file"),
        "trailing dots and spaces are stripped as the unprefixed call would");
  Check(Equal(ExtendedLengthPath(L"\\\\server\\share\\dir\\file"), L"\\\\?\\UNC\\server\\share\\dir\\file"),
        "UNC path uses the UNC form");
  Check(Equal(ExtendedLengthPath(L"//server/share/file"), L"\\\\?\\UNC\\server\\share\\file"),
        "UNC path with '/' uses the UNC form");
  Check(Equal(ExtendedLengthPath(L"\\\\?\\C:\\already\\x"), L"\\\\?\\C:\\already\\x"), "extended path is unchanged");
  Check(Equal(ExtendedLengthPath(L"\\\\?\\C:\\literal/name"), L"\\\\?\\C:\\literal/name"),
        "extended path is literal: no separator rewriting");
  Check(Equal(ExtendedLengthPath(L"\\\\?\\UNC\\server\\share"), L"\\\\?\\UNC\\server\\share"),
        "extended UNC path is unchanged");
  Check(Equal(ExtendedLengthPath(L"\\??\\C:\\nt"), L"\\??\\C:\\nt"), "NT path is unchanged");
  Check(Equal(ExtendedLengthPath(L"\\\\.\\pipe\\gesher"), L"\\\\.\\pipe\\gesher"), "device path is unchanged");
  Check(Equal(ExtendedLengthPath(L"NUL"), L"NUL"), "device name is unchanged");
  Check(Equal(ExtendedLengthPath(L"relative\\file"), L"relative\\file"), "relative path is unchanged");
  Check(Equal(ExtendedLengthPath(L"C:file"), L"C:file"), "drive-relative path is unchanged");
  Check(Equal(ExtendedLengthPath(L"\\rooted\\file"), L"\\rooted\\file"), "rooted path is unchanged");
  std::wstring long_path = L"C:\\ProgramData\\Gesher Protected Android";
  while (long_path.size() < 400) long_path += L"\\component-of-a-long-name";
  Check(Equal(ExtendedLengthPath(long_path), L"\\\\?\\" + long_path), "path beyond MAX_PATH gains the prefix");
  Check(Equal(ExtendedLengthPath(ExtendedLengthPath(long_path)), L"\\\\?\\" + long_path), "the spelling is idempotent");
}

// The unprefixed name, as the authority builds it, and its extended spelling.
struct Tree {
  std::wstring root;
  std::vector<std::wstring> directories;
  std::vector<std::wstring> files;
  bool Directory(const std::wstring& path) {
    const auto native = gesher::ExtendedLengthPath(path);
    if (!CreateDirectoryW(native.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    directories.push_back(native);
    return true;
  }
  bool File(const std::wstring& path, const char* text) {
    const auto native = gesher::ExtendedLengthPath(path);
    const HANDLE file = CreateFileW(native.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    files.push_back(native);
    DWORD written = 0;
    const DWORD size = static_cast<DWORD>(std::strlen(text));
    const bool ok = WriteFile(file, text, size, &written, nullptr) && written == size;
    CloseHandle(file);
    return ok;
  }
  ~Tree() {
    for (auto it = files.rbegin(); it != files.rend(); ++it) DeleteFileW(it->c_str());
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) RemoveDirectoryW(it->c_str());
  }
};

std::wstring FinalName(HANDLE handle) {
  std::wstring final(32768, L'\0');
  const DWORD size = GetFinalPathNameByHandleW(handle, final.data(), static_cast<DWORD>(final.size()), FILE_NAME_NORMALIZED);
  if (!size || size >= final.size()) return {};
  final.resize(size);
  return final;
}

void LongTree(const std::wstring& base) {
  Tree tree;
  // A protected root of the reported length, then an application's names.
  std::wstring root = base + L"\\gesher-906-" + std::to_wstring(GetCurrentProcessId());
  Check(tree.Directory(root), "fixture root");
  root += L"\\desktop-0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  Check(tree.Directory(root), "fixture desktop profile root");
  const std::wstring data = root + L"\\data";
  Check(tree.Directory(data), "fixture data root");
  const std::wstring logs = root + L"\\logs";
  Check(tree.Directory(logs), "fixture logs");
  std::wstring package = L"com.socialnmobile.dictapps.notepad.color.note";
  while (logs.size() + package.size() + 40 < kMaxPath + 20) package += L".long";
  const std::wstring installation = L"11111111-2222-3333-4444-555555555555";
  const std::wstring logcat = logs + L"\\" + package + L"." + installation + L".logcat";
  Check(logcat.size() > kMaxPath, "fixture log name exceeds MAX_PATH");

  // The bug: an unprefixed CreateFileW of that name fails on Windows (this test
  // executable declares no longPathAware). Wine accepts long names anyway.
  if (!UnderWine()) {
    const HANDLE plain = CreateFileW(logcat.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const DWORD error = GetLastError();
    if (plain != INVALID_HANDLE_VALUE) {
      CloseHandle(plain);
      DeleteFileW(gesher::ExtendedLengthPath(logcat).c_str());
    }
    SetLastError(error);
    Check(plain == INVALID_HANDLE_VALUE, "control: the unprefixed name beyond MAX_PATH is refused");
  }

  // MakeLogs: create the application's .logcat with its extended name.
  Check(tree.File(logcat, "log\n"), "create the long .logcat");
  const auto native_logcat = gesher::ExtendedLengthPath(logcat);
  Check(GetFileAttributesW(native_logcat.c_str()) != INVALID_FILE_ATTRIBUTES, "attributes of the long .logcat");
  const HANDLE append = CreateFileW(native_logcat.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  Check(append != INVALID_HANDLE_VALUE, "reopen the long .logcat for append");
  // Wine's GetFinalPathNameByHandleW stops at MAX_PATH (ERROR_MORE_DATA), as
  // Windows' does not. The checks that rely on it run on Windows; under Wine
  // the same production helpers run on names below MAX_PATH instead.
  const bool final_names = !UnderWine();
  if (!final_names) std::printf("Wine: final-name checks use paths below MAX_PATH\n");
  if (append != INVALID_HANDLE_VALUE) {
    // compiler.read-inputs: the final name equals "\\?\" + the requested path.
    if (final_names) Check(SameIgnoringCase(FinalName(append), L"\\\\?\\" + logcat), "final name matches the requested long path");
    CloseHandle(append);
  }
  WIN32_FIND_DATAW entry{};
  const auto pattern = gesher::ExtendedLengthPath(logs + L"\\" + package + L".*");
  const HANDLE search = FindFirstFileW(pattern.c_str(), &entry);
  Check(search != INVALID_HANDLE_VALUE, "enumerate beside the long .logcat");
  if (search != INVALID_HANDLE_VALUE) FindClose(search);

  // Temporary(): a long directory, a rename and a removal within it.
  const std::wstring temporary = root + L"\\tmp";
  Check(tree.Directory(temporary), "fixture tmp");
  const std::wstring app_temporary = temporary + L"\\" + package + L"." + installation + L".directory-beyond-max-path";
  Check(app_temporary.size() > kMaxPath - 12, "fixture temporary directory exceeds CreateDirectoryW's limit");
  Check(tree.Directory(app_temporary), "create the long temporary directory");
  const std::wstring pending = app_temporary + L"\\record.pending";
  const std::wstring record = app_temporary + L"\\record";
  const bool created = tree.File(pending, "x");
  Check(created, "create a long pending record");
  const bool renamed = created && MoveFileExW(gesher::ExtendedLengthPath(pending).c_str(),
                                              gesher::ExtendedLengthPath(record).c_str(), MOVEFILE_WRITE_THROUGH);
  Check(renamed, "rename a long pending record");
  // Clean up the record under its new name; only the pending entry is replaced.
  if (renamed) tree.files.back() = gesher::ExtendedLengthPath(record);

  // Production helpers on a data root whose children exceed MAX_PATH.
  std::wstring deep = data;
  if (final_names) {
    while (deep.size() < kMaxPath) {
      deep += L"\\deep-component";
      Check(tree.Directory(deep), "fixture deep data root");
    }
  } else {
    package = L"com.socialnmobile.dictapps.notepad.color.note";
  }
  const std::wstring storage_file = final_names ? logcat : deep + L"\\storage-access";
  if (!final_names) Check(tree.File(storage_file, "x"), "fixture storage-access file");
  Check(storage_file.size() > kMaxPath || !final_names, "fixture storage-access file exceeds MAX_PATH");
  Check(tree.Directory(deep + L"\\system"), "fixture system");
  Check(tree.Directory(deep + L"\\system\\package-enabled-owners"), "fixture owners");
  Check(tree.File(deep + L"\\system\\package-enabled-owners\\" + package, "11111111-2222-3333-4444-555555555555"),
        "fixture owner marker");
  HANDLE pin = nullptr;
  Check(gesher::usb_storage::PinProtectedOwnerMarker(deep, package, installation, &pin) == ERROR_SUCCESS && pin,
        "pin an owner marker beyond MAX_PATH");
  if (pin) CloseHandle(pin);

  alignas(SID) BYTE users[SECURITY_MAX_SID_SIZE]{};
  DWORD users_size = sizeof(users);
  Check(CreateWellKnownSid(WinBuiltinUsersSid, nullptr, users, &users_size) != FALSE, "well-known fixture trustee");
  Check(gesher::appcontainer::SetStorageAccess(storage_file, users, FILE_GENERIC_READ, false) == ERROR_SUCCESS,
        "set storage access on a long file");
  Check(gesher::appcontainer::Revoke(storage_file, users) == ERROR_SUCCESS, "revoke storage access on a long file");

  Check(tree.Directory(deep + L"\\system\\storage-policy"), "fixture storage policy");
  Check(tree.Directory(deep + L"\\system\\storage-policy\\" + package), "fixture package storage policy");
  Check(tree.File(deep + L"\\system\\storage-policy\\" + package + L"\\policy", "policy"), "fixture policy file");
  Check(gesher::usb_storage::GrantProtectedStoragePolicy(deep, package, users) == ERROR_SUCCESS,
        "grant a storage policy beyond MAX_PATH");
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  Spelling();
  std::wstring base;
  if (argc >= 2) {
    base = argv[1];
  } else {
    wchar_t temporary[MAX_PATH + 1]{};
    const DWORD length = GetTempPathW(MAX_PATH + 1, temporary);
    Check(length > 0 && length <= kMaxPath, "temporary directory");
    base.assign(temporary, length);
  }
  std::wstring absolute(32768, L'\0');
  const DWORD length = GetFullPathNameW(base.c_str(), static_cast<DWORD>(absolute.size()), absolute.data(), nullptr);
  Check(length > 0 && length < absolute.size(), "absolute fixture directory");
  absolute.resize(length);
  // The owner marker check compares the final (long) name: no 8.3 aliases.
  std::wstring expanded(32768, L'\0');
  const DWORD long_length = GetLongPathNameW(absolute.c_str(), expanded.data(), static_cast<DWORD>(expanded.size()));
  Check(long_length > 0 && long_length < expanded.size(), "long fixture directory name");
  if (long_length > 0 && long_length < expanded.size()) absolute.assign(expanded.data(), long_length);
  while (absolute.size() > 3 && absolute.back() == L'\\') absolute.pop_back();

  LongTree(absolute);

  if (failures) {
    std::fprintf(stderr, "%d extended-length path check(s) failed\n", failures);
    return 1;
  }
  std::printf("extended-length path checks passed\n");
  return 0;
}
