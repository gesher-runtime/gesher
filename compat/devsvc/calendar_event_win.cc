// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "calendar_event_win.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <string>

namespace dev {
namespace {

constexpr wchar_t kBegin[] = L"BEGIN:VCALENDAR\r\n";
constexpr wchar_t kEnd[] = L"END:VCALENDAR\r\n";
constexpr wchar_t kExtension[] = L".ics";

bool EndsWith(const std::wstring& value, const std::wstring& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

uint64_t Ticks(const FILETIME& time) {
  return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

uint64_t Now() {
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  return Ticks(now);
}

// A directory that is there or was just made, and is not a link elsewhere.
bool EnsurePlainDirectory(const std::wstring& path) {
  if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
    return false;
  }
  DWORD attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
         !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

// Whether `path` is a full path: a drive and its root ("C:\..." or "C:/..."), or a UNC or
// device path ("\\server\share\...", "\\?\C:\..."). A relative path ("Data", the
// drive-relative "C:Data", the root-relative "\Data") depends on the process's current
// directory or drive.
bool IsFullPath(const std::wstring& path) {
  auto separator = [](wchar_t c) { return c == L'\\' || c == L'/'; };
  wchar_t drive = static_cast<wchar_t>(path.empty() ? 0 : (path[0] | 0x20));
  if (path.size() >= 3 && drive >= L'a' && drive <= L'z' && path[1] == L':' && separator(path[2])) return true;
  return path.size() >= 3 && separator(path[0]) && separator(path[1]);
}

// Gesher's profile directory of the current user, as the launcher names it (gesher-app's
// SetupProfileEnv, gesher-runtime-files.ps1's Get-GesherProfileRoot) and the protected
// runtime passes it to its desktop helpers: GESHER_PROFILE, an explicitly selected or the
// portable profile (GesherPortable\Data), as a full path; otherwise %LOCALAPPDATA%\Gesher.
// The launcher always exports a full path, so a relative GESHER_PROFILE, which would name
// a folder under whatever directory this process runs in, gives no profile (and no event
// folder) rather than a guess.
std::wstring ProfileDirectory() {
  DWORD size = GetEnvironmentVariableW(L"GESHER_PROFILE", nullptr, 0);
  if (size > 1) {
    std::wstring value(size, L'\0');
    DWORD length = GetEnvironmentVariableW(L"GESHER_PROFILE", value.data(), size);
    if (length == 0 || length >= size) return {};
    value.resize(length);
    if (!IsFullPath(value)) return {};
    DWORD full_size = GetFullPathNameW(value.c_str(), 0, nullptr, nullptr);
    if (full_size == 0) return {};
    std::wstring full(full_size, L'\0');
    DWORD full_length = GetFullPathNameW(value.c_str(), full_size, full.data(), nullptr);
    if (full_length == 0 || full_length >= full_size) return {};
    full.resize(full_length);
    while (full.size() > 3 && full.back() == L'\\') full.pop_back();
    return full;
  }
  PWSTR local = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &local))) {
    return {};
  }
  std::wstring gesher = std::wstring(local) + L"\\Gesher";
  CoTaskMemFree(local);
  return gesher;
}

std::string Utf8(const std::wstring& text) {
  int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                 static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string out(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                      out.data(), size, nullptr, nullptr);
  return out;
}

// A name no other event file has: a new GUID without its braces.
std::wstring NewFileName() {
  GUID guid{};
  wchar_t text[40]{};
  if (FAILED(CoCreateGuid(&guid)) || StringFromGUID2(guid, text, 40) != 39) return {};
  return std::wstring(text + 1, 36) + kExtension;
}

bool WriteAll(HANDLE file, const std::string& bytes) {
  DWORD written = 0;
  return WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
         written == bytes.size();
}

// ShellExecuteExW of the file with the "open" verb, as Explorer opens it. COM is
// initialized for the shell (an STA without OLE1 DDE, as ShellExecuteEx asks); a thread
// whose COM is already initialized keeps its own.
bool OpenWithDefaultApp(const std::wstring& path) {
  HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  AllowSetForegroundWindow(ASFW_ANY);
  SHELLEXECUTEINFOW info{};
  info.cbSize = sizeof(info);
  info.hwnd = GetForegroundWindow();
  // NOASYNC: the request completes before this (worker) thread returns.
  info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
  info.lpVerb = L"open";
  info.lpFile = path.c_str();
  info.nShow = SW_SHOWNORMAL;
  bool opened = ShellExecuteExW(&info) != FALSE;
  if (opened && info.hProcess != nullptr) {
    AllowSetForegroundWindow(GetProcessId(info.hProcess));
    CloseHandle(info.hProcess);
  }
  if (SUCCEEDED(com)) CoUninitialize();
  return opened;
}

}  // namespace

bool IsCalendarObject(const std::wstring& ics) {
  return ics.size() <= kMaxCalendarEventChars && ics.find(L'\0') == std::wstring::npos &&
         ics.compare(0, std::wstring(kBegin).size(), kBegin) == 0 && EndsWith(ics, kEnd);
}

std::wstring CalendarEventFolder() {
  std::wstring profile = ProfileDirectory();
  if (profile.empty()) return {};
  std::wstring folder = profile + (profile.back() == L'\\' ? L"" : L"\\") + L"calendar-events";
  return EnsurePlainDirectory(profile) && EnsurePlainDirectory(folder) ? folder : std::wstring();
}

std::wstring WriteCalendarEventFile(const std::wstring& folder, const std::wstring& ics,
                                    unsigned long* error) {
  auto fail = [error](DWORD code) {
    if (error != nullptr) *error = code;
    return std::wstring();
  };
  std::string bytes = Utf8(ics);
  if (bytes.empty()) return fail(ERROR_NO_UNICODE_TRANSLATION);
  std::wstring name = NewFileName();
  if (name.empty()) return fail(ERROR_GEN_FAILURE);
  std::wstring path = folder + L"\\" + name;
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return fail(GetLastError());
  bool written = WriteAll(file, bytes);
  DWORD write_error = written ? ERROR_SUCCESS : GetLastError();
  CloseHandle(file);
  if (!written) {
    DeleteFileW(path.c_str());
    return fail(write_error != ERROR_SUCCESS ? write_error : ERROR_WRITE_FAULT);
  }
  if (error != nullptr) *error = ERROR_SUCCESS;
  return path;
}

int RemoveStaleCalendarEvents(const std::wstring& folder, uint64_t now) {
  WIN32_FIND_DATAW found{};
  HANDLE search = FindFirstFileExW((folder + L"\\*").c_str(), FindExInfoBasic, &found,
                                   FindExSearchNameMatch, nullptr, 0);
  if (search == INVALID_HANDLE_VALUE) return 0;
  int removed = 0;
  do {
    std::wstring name = found.cFileName;
    // The long name decides: a "*.ics" pattern would also match short (8.3) names.
    bool event_file = EndsWith(name, kExtension) &&
                      !(found.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    uint64_t written = Ticks(found.ftLastWriteTime);
    if (event_file && now > written && now - written > kCalendarEventLifetime &&
        DeleteFileW((folder + L"\\" + name).c_str())) {
      ++removed;
    }
  } while (FindNextFileW(search, &found));
  FindClose(search);
  return removed;
}

CalendarEventOpen OpenCalendarEvent(const std::wstring& ics) {
  if (!IsCalendarObject(ics)) return CalendarEventOpen::kInvalidEvent;
  std::wstring folder = CalendarEventFolder();
  if (folder.empty()) return CalendarEventOpen::kNoFolder;
  RemoveStaleCalendarEvents(folder, Now());
  std::wstring path = WriteCalendarEventFile(folder, ics, nullptr);
  if (path.empty()) return CalendarEventOpen::kWriteFailed;
  if (OpenWithDefaultApp(path)) return CalendarEventOpen::kOpened;
  // No app took the file, so nothing will read it.
  DeleteFileW(path.c_str());
  return CalendarEventOpen::kNotOpened;
}

}  // namespace dev
