// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Prompts that a command started hidden still shows (issue 989).
//
// The elevated retry of a private device command (ElevatedRun in
// private_device_launcher.cc) is started with SW_HIDE so that its console stays
// hidden. Windows takes a process's startup show state (STARTUPINFO's
// wShowWindow with STARTF_USESHOWWINDOW) in place of what the first ShowWindow
// of its first top-level window asks for. With nothing else shown first, that
// is the prompt: the portable password dialog or the isolation warning stayed
// hidden and the command, and the Control Center behind it, waited for it
// forever. The public launcher avoids it by not passing the state on
// (StartChild in gesher_launch.cc); ShellExecuteEx's runas has no
// CREATE_NO_WINDOW, so here the prompt shows itself.
#pragma once
#include <windows.h>

namespace gesher::shell {
// Shows a prompt's top-level window, also when the startup show state took
// the first ShowWindow (it is used once), and brings it to the foreground.
inline void ShowPrompt(HWND window) {
  for (int attempt = 0; attempt < 3 && !IsWindowVisible(window); ++attempt)
    ShowWindow(window, SW_SHOWNORMAL);
  BringWindowToTop(window);
  SetForegroundWindow(window);
}

// While it exists, every top-level dialog this thread creates (such as a
// MessageBoxW's) is shown as ShowPrompt shows it, once it has initialized.
class VisiblePrompts {
 public:
  VisiblePrompts() : hook_(SetWindowsHookExW(WH_CALLWNDPROCRET, Initialized, nullptr,
                                             GetCurrentThreadId())) {}
  ~VisiblePrompts() { if (hook_) UnhookWindowsHookEx(hook_); }
  VisiblePrompts(const VisiblePrompts&) = delete;
  VisiblePrompts& operator=(const VisiblePrompts&) = delete;

 private:
  static LRESULT CALLBACK Initialized(int code, WPARAM sent, LPARAM data) {
    const auto* message = reinterpret_cast<const CWPRETSTRUCT*>(data);
    if (code == HC_ACTION && message->message == WM_INITDIALOG &&
        !(GetWindowLongW(message->hwnd, GWL_STYLE) & WS_CHILD))
      ShowPrompt(message->hwnd);
    return CallNextHookEx(nullptr, code, sent, data);
  }
  HHOOK hook_;
};
}  // namespace gesher::shell
