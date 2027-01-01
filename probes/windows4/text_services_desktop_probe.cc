// Issue #915: Windows' text services (TSF) under an isolated app's desktop
// access, independent of ART, WebView2 and the protected runtime.
//
// Before issue #915's change, an isolated app's desktop handle had only the
// access PrepareRuntimeDesktop (compat/usb_storage/protected_identity.cc)
// granted its private identity and runtime capability: read, create window
// and menu, enumerate and write objects, without DESKTOP_HOOKCONTROL. It now
// grants DESKTOP_HOOKCONTROL as well; this fixture keeps both accesses. A
// fresh thread that joins this fixture's own desktop through a handle opened
// with just that access has the same desktop rights, without an AppContainer
// or another Windows account. What the right allows beyond the holder's own
// threads is qualified by hook_isolation_probe.cc.
// The check (text_services_check.h) runs before the thread has a window or a
// COM apartment, as SetThreadDesktop requires.
//
// Asserted: the fixture's thread can join with that access, a thread-local
// window hook is refused there, and with DESKTOP_HOOKCONTROL added the same
// thread hooks its messages and starts TSF as Chromium's TSFBridge does.
// Reported, not asserted: whether TSF starts without the hook right. That is
// what issue #915 has to establish on a real Windows desktop.
#include <windows.h>
#include <cstdio>
#include "text_services_check.h"

namespace {
int failures = 0;
void Check(bool okay, const char* label) {
  std::printf("%s  windows4 TSF desktop: %s\n", okay ? "PASS" : "FAIL", label);
  std::fflush(stdout);
  if (!okay) ++failures;
}

constexpr ACCESS_MASK kIsolatedDesktopAccess = DESKTOP_READOBJECTS | DESKTOP_CREATEWINDOW |
    DESKTOP_CREATEMENU | DESKTOP_ENUMERATE | DESKTOP_WRITEOBJECTS;

struct DesktopCheck {
  const wchar_t* name = nullptr;
  ACCESS_MASK access = 0;
  DWORD open_error = ERROR_GEN_FAILURE;
  DWORD join_error = ERROR_GEN_FAILURE;
  HRESULT apartment = E_FAIL;
  gesher::input::TextServicesCheck check;
};

DWORD WINAPI CheckOnDesktop(void* parameter) {
  auto& state = *static_cast<DesktopCheck*>(parameter);
  HDESK desktop = OpenDesktopW(state.name, 0, FALSE, state.access);
  if (desktop == nullptr) {
    state.open_error = GetLastError();
    return 0;
  }
  state.open_error = ERROR_SUCCESS;
  state.join_error = SetThreadDesktop(desktop) ? ERROR_SUCCESS : GetLastError();
  if (state.join_error == ERROR_SUCCESS) {
    state.apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(state.apartment)) {
      state.check = gesher::input::CheckTextServices();
      CoUninitialize();
    }
  } else {
    CloseDesktop(desktop);
  }
  // An assigned desktop cannot be closed by its thread; the exit releases it.
  return 0;
}

DesktopCheck RunOnDesktop(const wchar_t* name, ACCESS_MASK access) {
  DesktopCheck state;
  state.name = name;
  state.access = access;
  HANDLE thread = CreateThread(nullptr, 0, CheckOnDesktop, &state, 0, nullptr);
  if (thread == nullptr) return state;
  WaitForSingleObject(thread, INFINITE);
  CloseHandle(thread);
  return state;
}

void Report(const char* label, const DesktopCheck& state) {
  char described[256];
  gesher::input::DescribeTextServicesCheck(state.check, described, sizeof(described));
  std::printf("INFO  windows4 TSF desktop: %s: open %lu, join %lu, COM 0x%08lx, %s\n", label,
              static_cast<unsigned long>(state.open_error), static_cast<unsigned long>(state.join_error),
              static_cast<unsigned long>(state.apartment), described);
  std::fflush(stdout);
}
}  // namespace

int main() {
  wchar_t name[256] = {};
  DWORD size = 0;
  const bool named = GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, name,
                                               sizeof(name) - sizeof(name[0]), &size) != FALSE;
  Check(named, "the fixture's own desktop has a name to reopen");
  if (named) {
    const DesktopCheck isolated = RunOnDesktop(name, kIsolatedDesktopAccess);
    Report("an isolated app's desktop access", isolated);
    Check(isolated.open_error == ERROR_SUCCESS && isolated.join_error == ERROR_SUCCESS &&
              SUCCEEDED(isolated.apartment),
          "a thread joins the desktop with only an isolated app's access");
    Check(isolated.check.hook_error == ERROR_ACCESS_DENIED,
          "without DESKTOP_HOOKCONTROL the thread cannot hook its own messages");

    const DesktopCheck hooks = RunOnDesktop(name, kIsolatedDesktopAccess | DESKTOP_HOOKCONTROL);
    Report("the same access with DESKTOP_HOOKCONTROL", hooks);
    Check(hooks.open_error == ERROR_SUCCESS && hooks.join_error == ERROR_SUCCESS && SUCCEEDED(hooks.apartment) &&
              hooks.check.hook_error == ERROR_SUCCESS && hooks.check.step == nullptr,
          "with DESKTOP_HOOKCONTROL added, the thread hooks its messages and starts TSF as Chromium does");
  }
  std::printf("%d windows4 TSF desktop check(s) failed\n", failures);
  return failures;
}
