// Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0
//
// gesher::shell::ReadShortcut (issue 902): what an app's Start menu shortcut says, as
// AppShell.gesherAppShortcut compares it, read back from shortcuts CreateShortcut saved;
// what is not a shortcut file reads as none.
#include <windows.h>
#include <cstdio>
#include <string>
#include "../../compat/shell/shell_win32.h"

namespace shell = gesher::shell;

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
  std::printf("%s  shortcut_read_test: %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++failures;
}

std::u16string Utf16(const std::wstring& text) { return std::u16string(text.begin(), text.end()); }

}  // namespace

int main() {
  // Wine (9) saves no property store in a shortcut file: there, the AppUserModelID is
  // checked only as absent, not as read back.
  const bool wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
  const std::u16string saved_id = wine ? u"" : u"Gesher.App.com.example.notes";
  wchar_t parent[MAX_PATH], directory[MAX_PATH], target[MAX_PATH];
  if (!GetTempPathW(MAX_PATH, parent) || !GetTempFileNameW(parent, L"gsh", 0, directory) ||
      !DeleteFileW(directory) || !CreateDirectoryW(directory, nullptr) ||
      !GetModuleFileNameW(nullptr, target, MAX_PATH)) {
    return 2;
  }
  const std::wstring folder(directory);
  const std::u16string executable = Utf16(target);
  const std::u16string icon = Utf16(folder + L"\\icon.ico");
  const std::wstring app = folder + L"\\Notes.lnk";
  const std::wstring bare = folder + L"\\Bare.lnk";
  const std::wstring text = folder + L"\\Text.lnk";
  const std::wstring sub = folder + L"\\Folder.lnk";
  const std::wstring linked = folder + L"\\Linked.lnk";

  // An app's shortcut, as AppShell.registerPublic saves it.
  long hr = shell::CreateShortcut(Utf16(app), executable, u"launch com.example.notes",
                                  Utf16(folder), icon, u"Run Notes (com.example.notes)",
                                  u"Gesher.App.com.example.notes");
  shell::ShortcutInfo info;
  info.target = u"stale";
  bool read = hr == 0 && shell::ReadShortcut(Utf16(app), &info);
  Check(read && _wcsicmp(reinterpret_cast<const wchar_t*>(info.target.c_str()), target) == 0,
        "the target is the saved executable");
  Check(read && info.arguments == u"launch com.example.notes", "the arguments are exactly the saved ones");
  Check(read && info.app_id == saved_id, wine ? "System.AppUserModel.ID: none saved under Wine"
                                              : "System.AppUserModel.ID is read from the property store");
  Check(read && info.icon == icon, "the icon location (index 0) is the saved icon");

  // A shortcut without an AppUserModelID or icon (as a user makes one).
  hr = shell::CreateShortcut(Utf16(bare), executable, u"", u"", u"", u"", u"");
  info = shell::ShortcutInfo();
  read = hr == 0 && shell::ReadShortcut(Utf16(bare), &info);
  Check(read && info.app_id.empty() && info.arguments.empty() && !info.target.empty(),
        "a shortcut without an AppUserModelID reads with none");

  // What is not a shortcut file reads as none, and leaves nothing behind in info.
  HANDLE file = CreateFileW(text.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  DWORD written = 0;
  const bool wrote = file != INVALID_HANDLE_VALUE && WriteFile(file, "not a link", 10, &written, nullptr);
  if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
  info.target = u"stale";
  Check(wrote && !shell::ReadShortcut(Utf16(text), &info) && info.target.empty(), "a text file named .lnk is no shortcut");
  Check(CreateDirectoryW(sub.c_str(), nullptr) && !shell::ReadShortcut(Utf16(sub), &info), "a directory is no shortcut");
  Check(!shell::ReadShortcut(Utf16(folder + L"\\Missing.lnk"), &info), "a missing file is no shortcut");
  // A symbolic link to the app's shortcut: another file's contents. Creating one may need a
  // privilege (or Developer Mode); without it there is nothing to check.
  if (CreateSymbolicLinkW(linked.c_str(), app.c_str(), 0x2 /* ALLOW_UNPRIVILEGED_CREATE */)) {
    Check(!shell::ReadShortcut(Utf16(linked), &info), "a symbolic link to a shortcut is not read");
    DeleteFileW(linked.c_str());
  } else {
    std::printf("SKIP  shortcut_read_test: no symbolic link (error %lu)\n", GetLastError());
  }
  // Reading changed nothing: the app's shortcut reads the same again.
  shell::ShortcutInfo again;
  Check(shell::ReadShortcut(Utf16(app), &again) && again.arguments == u"launch com.example.notes" &&
            again.app_id == saved_id,
        "reading leaves the shortcut as it was");

  DeleteFileW(app.c_str());
  DeleteFileW(bare.c_str());
  DeleteFileW(text.c_str());
  RemoveDirectoryW(sub.c_str());
  Check(RemoveDirectoryW(directory) != 0, "the fixture folder is removed");
  return failures == 0 ? 0 : 1;
}
