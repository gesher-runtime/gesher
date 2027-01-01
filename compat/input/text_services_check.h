// Whether the calling thread can start Windows' text services (TSF) the way
// Chromium's ui::TSFBridge does (ui/base/ime/win/tsf_bridge.cc), and whether
// its desktop lets it set a window hook on itself.
//
// Issue #915: in an isolated app, WebView2's browser process (a child of the
// app, with its token and desktop) has no TSFBridge, and WebView2 159
// dereferences the missing bridge when it handles a mouse button
// (EmbeddedBrowserMainDesktopWindowTreeHostWin::RefocusTextInputClientIfNecessary
// after ui::TSFBridge::GetInstance() returned null). Gesher's own TSF adapter
// fails the same way in isolated apps ("gesher-ime: TSF attach failed"). This
// check names the first call that fails, so a log shows which part of the
// isolated process's environment TSF is missing. A thread-local hook needs
// DESKTOP_HOOKCONTROL on the thread's desktop; the isolated app's desktop
// grant (PrepareRuntimeDesktop) includes it since issue #915's change.
//
// The thread must be in a COM apartment. The check activates TSF on it and
// deactivates it again, so it is meant for a thread of its own (the WebView
// host runs it on one) or a fixture's thread. Header-only: the WebView host,
// the input fixtures and the probe share it without another library.
#pragma once
#include <windows.h>
#include <msctf.h>
#include <stdio.h>

namespace gesher::input {

struct TextServicesCheck {
  // SetWindowsHookExW(WH_CBT) for this thread: ERROR_SUCCESS, or its error.
  DWORD hook_error = ERROR_SUCCESS;
  // The first TSF call that failed, in Chromium's TSFBridge order, or null.
  const char* step = nullptr;
  HRESULT result = S_OK;
};

inline LRESULT CALLBACK TextServicesCheckHook(int code, WPARAM argument, LPARAM data) {
  return CallNextHookEx(nullptr, code, argument, data);
}

inline TextServicesCheck CheckTextServices() {
  TextServicesCheck check;
  SetLastError(ERROR_SUCCESS);
  HHOOK hook = SetWindowsHookExW(WH_CBT, TextServicesCheckHook, nullptr, GetCurrentThreadId());
  if (hook != nullptr) {
    UnhookWindowsHookEx(hook);
  } else {
    const DWORD error = GetLastError();
    check.hook_error = error != ERROR_SUCCESS ? error : ERROR_GEN_FAILURE;
  }
  const auto failed = [&check](const char* step, HRESULT result) {
    check.step = step;
    check.result = result;
    return check;
  };
  ITfInputProcessorProfiles* profiles = nullptr;
  HRESULT result = CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
      IID_ITfInputProcessorProfiles, reinterpret_cast<void**>(&profiles));
  if (FAILED(result)) return failed("CoCreateInstance(CLSID_TF_InputProcessorProfiles)", result);
  profiles->Release();
  ITfThreadMgr* manager = nullptr;
  result = CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_ITfThreadMgr,
      reinterpret_cast<void**>(&manager));
  if (FAILED(result)) return failed("CoCreateInstance(CLSID_TF_ThreadMgr)", result);
  TfClientId client = 0;
  result = manager->Activate(&client);
  if (FAILED(result)) {
    manager->Release();
    return failed("ITfThreadMgr::Activate", result);
  }
  ITfDocumentMgr* document = nullptr;
  result = manager->CreateDocumentMgr(&document);
  if (document != nullptr) document->Release();
  manager->Deactivate();
  manager->Release();
  if (FAILED(result)) return failed("ITfThreadMgr::CreateDocumentMgr", result);
  return check;
}

// The shortest description of a check for a log line, e.g.
// "window hook allowed, TSF ready" or
// "window hook denied (error 5), TSF failed at ITfThreadMgr::Activate (0x80004005)".
// Writes at most size - 1 characters and a terminator.
inline void DescribeTextServicesCheck(const TextServicesCheck& check, char* out, size_t size) {
  if (size == 0) return;
  char hook[48];
  if (check.hook_error == ERROR_SUCCESS) {
    snprintf(hook, sizeof(hook), "window hook allowed");
  } else {
    snprintf(hook, sizeof(hook), "window hook denied (error %lu)", static_cast<unsigned long>(check.hook_error));
  }
  if (check.step == nullptr) {
    snprintf(out, size, "%s, TSF ready", hook);
  } else {
    snprintf(out, size, "%s, TSF failed at %s (0x%08lx)", hook, check.step,
             static_cast<unsigned long>(check.result));
  }
}

}  // namespace gesher::input
