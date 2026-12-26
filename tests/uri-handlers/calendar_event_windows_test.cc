// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Windows host test of the calendar bridge's natives (nothing is launched):
// compat/devsvc/url_handlers_win.cc's QueryFileTypeHandler and
// compat/devsvc/calendar_event_win.cc's event files.
//
// - A file type is "registered" exactly when Windows resolves an "open" verb for the
//   extension: two throwaway per-user extensions under HKCU\Software\Classes (one whose
//   ProgID has an open command, one whose ProgID has none) are asked about and removed.
//   This machine's own .ics answer is printed, not asserted: a runner may have no
//   calendar app, and either answer must be a clean one.
// - Event files are written as UTF-8 (Hebrew included) under new names in a temporary
//   folder, and only "*.ics" files older than a day are removed from it.
// - The event folder is calendar-events in the Gesher profile: GESHER_PROFILE when it is
//   set (a temporary profile here), otherwise %LOCALAPPDATA%\Gesher.
//
//   cl /nologo /std:c++17 /EHsc /W4 /WX compat\devsvc\url_handlers_win.cc
//      compat\devsvc\calendar_event_win.cc tests\uri-handlers\calendar_event_windows_test.cc
//      /Fe:calendar-event-test.exe shlwapi.lib shell32.lib ole32.lib uuid.lib advapi32.lib user32.lib
#include "../../compat/devsvc/calendar_event_win.h"
#include "../../compat/devsvc/url_handlers_win.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const char* what) {
  ++g_checks;
  if (!condition) ++g_failures;
  std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
}

const char* Name(dev::FileTypeHandler h) {
  switch (h) {
    case dev::FileTypeHandler::kRegistered: return "registered";
    case dev::FileTypeHandler::kNotRegistered: return "not registered";
    case dev::FileTypeHandler::kInvalidExtension: return "invalid extension";
  }
  return "?";
}

void Expect(const std::wstring& extension, dev::FileTypeHandler expected, const char* what) {
  long hr = 0;
  dev::FileTypeHandler actual = dev::QueryFileTypeHandler(extension.c_str(), &hr);
  ++g_checks;
  if (actual != expected) {
    ++g_failures;
    std::printf("FAIL %s: %ls is %s (hr 0x%08lx), expected %s\n", what, extension.c_str(), Name(actual),
                static_cast<unsigned long>(hr), Name(expected));
  } else {
    std::printf("ok   %s: %ls is %s\n", what, extension.c_str(), Name(actual));
  }
}

bool SetValue(const std::wstring& path, const wchar_t* name, const std::wstring& value) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                      nullptr) != ERROR_SUCCESS) {
    return false;
  }
  LONG r = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                          static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
  return r == ERROR_SUCCESS;
}

void Notify() { SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr); }

void FileTypeAssociations() {
  // Not file extensions: nothing is asked of Windows.
  Expect(L"", dev::FileTypeHandler::kInvalidExtension, "empty");
  Expect(L"ics", dev::FileTypeHandler::kInvalidExtension, "no dot");
  Expect(L".", dev::FileTypeHandler::kInvalidExtension, "dot only");
  Expect(L".i cs", dev::FileTypeHandler::kInvalidExtension, "space");
  Expect(L"..\\ics", dev::FileTypeHandler::kInvalidExtension, "path");
  Expect(L".ics:stream", dev::FileTypeHandler::kInvalidExtension, "stream name");
  Expect(L"." + std::wstring(17, L'a'), dev::FileTypeHandler::kInvalidExtension, "too long");

  const std::wstring pid = std::to_wstring(GetCurrentProcessId());
  const std::wstring with_open = L".gtcal" + pid;   // at most 16 characters after the dot
  const std::wstring without_open = L".gtbare" + pid;
  const std::wstring progid = L"Gesher.CalendarTest." + pid;
  const std::wstring bare_progid = progid + L".Bare";
  const std::wstring classes = L"Software\\Classes\\";

  Expect(with_open, dev::FileTypeHandler::kNotRegistered, "unregistered extension");

  wchar_t system32[MAX_PATH];
  UINT n = GetSystemDirectoryW(system32, MAX_PATH);
  std::wstring command = L"\"" + std::wstring(system32, n) + L"\\cmd.exe\" /c exit \"%1\"";
  bool created = SetValue(classes + with_open, nullptr, progid) &&
                 SetValue(classes + progid + L"\\shell\\open\\command", nullptr, command) &&
                 SetValue(classes + without_open, nullptr, bare_progid) &&
                 SetValue(classes + bare_progid, nullptr, L"No verbs");
  Check(created, "per-user test file types created");
  if (created) {
    Notify();
    Expect(with_open, dev::FileTypeHandler::kRegistered, "per-user file type with an open command");
    Expect(without_open, dev::FileTypeHandler::kNotRegistered, "per-user file type without a verb");
  }
  for (const auto& key : {with_open, without_open, progid, bare_progid}) {
    RegDeleteTreeW(HKEY_CURRENT_USER, (classes + key).c_str());
  }
  Notify();
  Expect(with_open, dev::FileTypeHandler::kNotRegistered, "after removal");

  // This machine's own answer: reported, not asserted; it must be one of the two.
  long hr = 0;
  dev::FileTypeHandler ics = dev::QueryFileTypeHandler(L".ics", &hr);
  std::printf("info .ics: %s (hr 0x%08lx)\n", Name(ics), static_cast<unsigned long>(hr));
  Check(ics != dev::FileTypeHandler::kInvalidExtension, ".ics is asked about and answered cleanly");
}

const wchar_t kEvent[] =
    L"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\n"
    L"SUMMARY:\u05EA\u05D5\u05E8 \u05DC\u05E7\u05D5\u05E4\u05EA \u05D7\u05D5\u05DC\u05D9\u05DD\r\n"
    L"END:VEVENT\r\nEND:VCALENDAR\r\n";

std::string ReadAll(const std::wstring& path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return {};
  std::string bytes(65536, '\0');
  DWORD read = 0;
  BOOL ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
  CloseHandle(file);
  bytes.resize(ok ? read : 0);
  return bytes;
}

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

uint64_t Now() {
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  return (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
}

// A file whose last write was `age` (FILETIME units) ago.
bool MakeFile(const std::wstring& path, uint64_t age) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  uint64_t when = Now() - age;
  FILETIME time{static_cast<DWORD>(when), static_cast<DWORD>(when >> 32)};
  BOOL ok = SetFileTime(file, nullptr, nullptr, &time);
  CloseHandle(file);
  return ok != FALSE;
}

void EventFiles() {
  Check(dev::IsCalendarObject(kEvent), "a VCALENDAR object is one");
  Check(!dev::IsCalendarObject(L""), "empty is not");
  Check(!dev::IsCalendarObject(L"BEGIN:VCALENDAR\r\nEND:VCALENDAR"), "no final CRLF");
  Check(!dev::IsCalendarObject(L"<html>\r\nEND:VCALENDAR\r\n"), "not a calendar");
  Check(!dev::IsCalendarObject(std::wstring(L"BEGIN:VCALENDAR\r\n") + std::wstring(1, L'\0') + L"END:VCALENDAR\r\n"),
        "a NUL");
  Check(!dev::IsCalendarObject(L"BEGIN:VCALENDAR\r\n" + std::wstring(dev::kMaxCalendarEventChars, L'x') +
                               L"END:VCALENDAR\r\n"),
        "too long");
  Check(dev::OpenCalendarEvent(L"not an event") == dev::CalendarEventOpen::kInvalidEvent,
        "an invalid event is refused before anything is written or opened");

  // The runner's own GESHER_PROFILE, if any, is put back at the end.
  wchar_t inherited[32768]{};
  DWORD inherited_length = GetEnvironmentVariableW(L"GESHER_PROFILE", inherited, 32768);
  SetEnvironmentVariableW(L"GESHER_PROFILE", nullptr);
  std::wstring folder = dev::CalendarEventFolder();
  std::printf("info event folder: %ls\n", folder.c_str());
  PWSTR local = nullptr;
  std::wstring standard;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &local))) {
    standard = std::wstring(local) + L"\\Gesher\\calendar-events";
    CoTaskMemFree(local);
  }
  Check(!standard.empty() && folder == standard && (GetFileAttributesW(folder.c_str()) & FILE_ATTRIBUTE_DIRECTORY),
        "without GESHER_PROFILE the event folder is %LOCALAPPDATA%\\Gesher\\calendar-events");

  wchar_t temp[MAX_PATH]{};
  GetTempPathW(MAX_PATH, temp);
  std::wstring scratch = std::wstring(temp) + L"gesher-calendar-test-" + std::to_wstring(GetCurrentProcessId());
  CreateDirectoryW(scratch.c_str(), nullptr);

  // A selected or portable profile (GESHER_PROFILE, given here with a trailing separator).
  const std::wstring profile = scratch + L"\\profile";
  SetEnvironmentVariableW(L"GESHER_PROFILE", (profile + L"\\").c_str());
  std::wstring profile_folder = dev::CalendarEventFolder();
  std::printf("info event folder with GESHER_PROFILE: %ls\n", profile_folder.c_str());
  Check(profile_folder == profile + L"\\calendar-events" &&
            (GetFileAttributesW(profile_folder.c_str()) & FILE_ATTRIBUTE_DIRECTORY),
        "with GESHER_PROFILE the event folder is <profile>\\calendar-events, created");
  SetEnvironmentVariableW(L"GESHER_PROFILE", (profile + L"\\missing\\deeper").c_str());
  Check(dev::CalendarEventFolder().empty(), "a profile whose parent does not exist gives no folder");
  // The launcher always exports a full path; a relative one would follow the current
  // directory (or drive) and is refused.
  for (const wchar_t* relative : {L"calendar-test-profile", L"C:calendar-test-profile", L"\\calendar-test-profile"}) {
    SetEnvironmentVariableW(L"GESHER_PROFILE", relative);
    Check(dev::CalendarEventFolder().empty(), "a relative GESHER_PROFILE gives no folder");
  }
  // A forward-slash full path is a full path too.
  std::wstring forward = profile;
  for (wchar_t& c : forward) if (c == L'\\') c = L'/';
  SetEnvironmentVariableW(L"GESHER_PROFILE", forward.c_str());
  Check(!dev::CalendarEventFolder().empty(), "a full path with forward slashes is accepted");
  SetEnvironmentVariableW(L"GESHER_PROFILE",
                          inherited_length > 0 && inherited_length < 32768 ? inherited : nullptr);
  RemoveDirectoryW(profile_folder.c_str());
  RemoveDirectoryW(profile.c_str());

  unsigned long error = 1;
  std::wstring first = dev::WriteCalendarEventFile(scratch, kEvent, &error);
  std::wstring second = dev::WriteCalendarEventFile(scratch, kEvent, &error);
  Check(!first.empty() && !second.empty() && first != second && error == 0, "each event gets a new file");
  Check(first.size() > 4 && first.compare(first.size() - 4, 4, L".ics") == 0, "the file is an .ics file");
  const std::string expected =
      "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\n"
      "SUMMARY:\xD7\xAA\xD7\x95\xD7\xA8 \xD7\x9C\xD7\xA7\xD7\x95\xD7\xA4\xD7\xAA \xD7\x97\xD7\x95\xD7\x9C\xD7\x99\xD7\x9D\r\n"
      "END:VEVENT\r\nEND:VCALENDAR\r\n";
  Check(ReadAll(first) == expected, "the file holds the event as UTF-8 (Hebrew), without a BOM");

  std::wstring lone_surrogate = std::wstring(L"BEGIN:VCALENDAR\r\nSUMMARY:") + wchar_t(0xD800) + L"\r\nEND:VCALENDAR\r\n";
  std::wstring invalid = dev::WriteCalendarEventFile(scratch, lone_surrogate, &error);
  Check(invalid.empty() && error == ERROR_NO_UNICODE_TRANSLATION, "text that is not UTF-16 is not written");

  constexpr uint64_t hour = 60ull * 60 * 10'000'000;
  const std::wstring old_event = scratch + L"\\old.ics";
  const std::wstring fresh_event = scratch + L"\\fresh.ics";
  const std::wstring old_other = scratch + L"\\old.txt";
  const std::wstring old_longer = scratch + L"\\old.icsx";
  const std::wstring old_folder = scratch + L"\\folder.ics";
  bool made = MakeFile(old_event, 25 * hour) && MakeFile(fresh_event, 23 * hour) &&
              MakeFile(old_other, 25 * hour) && MakeFile(old_longer, 25 * hour) &&
              CreateDirectoryW(old_folder.c_str(), nullptr);
  Check(made, "stale-file fixtures created");
  int removed = dev::RemoveStaleCalendarEvents(scratch, Now());
  Check(removed == 1 && !Exists(old_event), "an event file older than a day is removed");
  Check(Exists(fresh_event) && Exists(first), "younger event files stay");
  Check(Exists(old_other) && Exists(old_longer) && Exists(old_folder), "only *.ics files are removed");

  for (const auto& path : {first, second, fresh_event, old_other, old_longer}) DeleteFileW(path.c_str());
  RemoveDirectoryW(old_folder.c_str());
  RemoveDirectoryW(scratch.c_str());
}

}  // namespace

int main() {
  FileTypeAssociations();
  EventFiles();
  std::printf("%s: %d checks, %d failures\n", g_failures == 0 ? "calendar-event PASSED" : "calendar-event FAILED",
              g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
