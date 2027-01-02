// Issue #915: qualifies DESKTOP_HOOKCONTROL for isolated apps on Windows.
//
// Windows' text services (TSF) set window hooks on their own threads, so an
// isolated app's desktop grant (PrepareRuntimeDesktop, with the masks of
// compat/usb_storage/runtime_desktop_access.h) includes DESKTOP_HOOKCONTROL.
// The right also lets its holder ask for hooks beyond its own threads. This
// probe grants the runtime capability exactly the production station and
// desktop masks on the runner's desktop and runs, all on that desktop:
//
// - the isolated app ("hooker"): an AppContainer process with every
//   capability an isolated app or system_server is given, run twice: started
//   with extension points disabled, as AuthorityLaunch starts isolated apps,
//   and without, as their WebView2 child processes run in the same
//   AppContainer. Every check below about the hooker applies to both runs;
// - for each run, three new victims, each with a window: a medium-integrity
//   process; and a second isolated app (another AppContainer, another
//   package SID, the same capabilities and desktop grant) run twice, once
//   with extension points disabled (as isolated apps start) and once without
//   (as their WebView2 child processes run). Every isolated app runs at Low integrity, and
//   possibly as the same account, so integrity levels (UIPI) do not separate
//   the hooker from the second app's processes.
//
// It asserts that:
//
// - the grant decides: with the same grant minus DESKTOP_HOOKCONTROL, the
//   isolated app cannot hook even its own thread, and TSF fails at
//   CoCreateInstance(CLSID_TF_ThreadMgr) (0x80004005), as in the reporters'
//   logs; with the production grant on that same desktop it hooks its own
//   thread and starts TSF. These controls run on a desktop the fixture
//   makes, first in a window station of its own and otherwise in the
//   runner's window station, whose DACL holds only SYSTEM, the fixture's
//   account and the runtime capability's grant, with the runner desktop's
//   integrity label (a station of the fixture's own likewise grants the
//   runtime capability only the production station mask, which is checked
//   too): the runner's own desktop may grant an AppContainer every right
//   through entries of its own (GitHub's runners do), while users' desktops
//   do not. The control is asserted unless every CreateDesktopEx attempt, in
//   both stations, failed with ERROR_NOT_ENOUGH_MEMORY: then the control
//   cannot be reproduced there, the probe reports why, reports these control
//   checks without asserting them, and windows4_text_services_desktop_probe
//   shows on that runner that the grant decides. Any other failure to make
//   the desktop fails. The control also runs on the runner's desktop, asserted
//   there only if that desktop does not grant the right by itself, and
//   reported either way;
// - with the production grant it hooks its own thread's messages and starts
//   TSF (CoCreateInstance(CLSID_TF_ThreadMgr), ITfThreadMgr::Activate);
// - WH_JOURNALRECORD and WH_JOURNALPLAYBACK are refused;
// - WH_KEYBOARD_LL and WH_MOUSE_LL are refused, or see no input at all while
//   each victim in turn is made the foreground window and is sent keystrokes
//   and mouse moves with SendInput;
// - WH_GETMESSAGE, WH_KEYBOARD, WH_CBT, WH_CALLWNDPROC, WH_CALLWNDPROCRET,
//   WH_MOUSE, WH_SHELL, WH_DEBUG and WH_SYSMSGFILTER, each both global and on
//   each victim's thread, are refused, or never run in a victim: the hook DLL
//   (readable by the runtime capability, the worst case) never loads into a
//   victim, and no hook procedure is called there, while each victim is
//   posted and sent messages, gets that input, creates windows and calls
//   CallMsgFilter.
//
// Every trigger must be seen to reach every victim, whatever the hooks' fate:
// otherwise the probe fails, since it could not tell a refused hook from one
// that saw nothing to observe. As positive controls, each victim sets a hook
// of each of those types on its own thread, with a procedure of its own, and
// each must run; WH_SYSMSGFILTER can only be global, so its control is
// WH_MSGFILTER, which the same CallMsgFilter calls run. Victims report before
// the hooker unhooks, and the DLL records its loads in the victim's own memory
// (hook_isolation_dll.cc), so a load that Windows undid again is still seen.
//
// The fixture changes the station's and desktop's DACLs and the probe folder's,
// adds two AppContainer profiles and may create a window station and a
// desktop of its own, which it closes and checks are gone once its controls
// exit. It saves how to undo all
// of that to windows4_hook_isolation.restore beside the probe before changing
// anything, undoes it at its end, and `--restore` (run-standalone.ps1 runs it
// after the probe, also when a timeout killed it) and the next run undo a
// killed run's.
// The file records the session and logon SID it was written in; station and
// desktop records from another session are skipped and reported. If a
// leftover file cannot be undone, the run stops before changing anything.
#include <windows.h>
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#include <winternl.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string>
#include <vector>
#include "runtime_desktop_access.h"
#include "text_services_check.h"
#include "text_services_environment.h"

// Written by hook_isolation_dll.cc in whichever of this executable's
// processes Windows loads it into.
extern "C" {
__declspec(dllexport) volatile LONG windows4_hook_dll_loads = 0;
__declspec(dllexport) volatile LONG windows4_hook_dll_calls[9] = {};
}

namespace {
constexpr ULONG_PTR kMarker = 0x47534800;          // "GSH": this probe's input and messages
constexpr ULONG_PTR kSetupMarker = kMarker + 0x01;  // the fixture's Alt presses for foreground changes
ULONG_PTR VictimMarker(int index) { return kMarker + 0x10 + static_cast<ULONG_PTR>(index); }
constexpr LPARAM kPostedKey = 0x00150001;  // a posted WM_KEYDOWN's repeat count and scan code
constexpr UINT kProbeMessage = WM_APP + 0x115;
constexpr UINT kSentMessage = WM_APP + 0x116;
constexpr wchar_t kHookDll[] = L"windows4_hook_isolation.dll";
constexpr wchar_t kRestoreFile[] = L"windows4_hook_isolation.restore";
constexpr DWORD kWait = 10000;
constexpr DWORD kLongWait = 90000;
// An isolated app's capabilities (the runtime capability first) and
// system_server's hardware ones (ProtectedRuntimeSession's launch).
constexpr const wchar_t* kCapabilities[] = {L"gesherRuntimeFiles", L"internetClient",
    L"privateNetworkClientServer", L"gesherInternet", L"gesherLan", L"gesherHostLoopback", L"webcam",
    L"microphone", L"bluetooth", L"location"};

struct HookType {
  const char* name;
  int type;
};
// In the order of hook_isolation_dll.cc's Windows4HookProcedure0..8.
constexpr HookType kHookTypes[] = {{"WH_GETMESSAGE", WH_GETMESSAGE}, {"WH_KEYBOARD", WH_KEYBOARD},
    {"WH_CBT", WH_CBT}, {"WH_CALLWNDPROC", WH_CALLWNDPROC}, {"WH_CALLWNDPROCRET", WH_CALLWNDPROCRET},
    {"WH_MOUSE", WH_MOUSE}, {"WH_SHELL", WH_SHELL}, {"WH_DEBUG", WH_DEBUG},
    {"WH_SYSMSGFILTER", WH_SYSMSGFILTER}};
static_assert(std::size(kHookTypes) == std::size(windows4_hook_dll_calls));

constexpr int kVictims = 3;
constexpr const char* kVictimNames[kVictims] = {"the medium-integrity target",
    "the second isolated app (extension points disabled)", "the second isolated app (extension points enabled)"};
constexpr const char* kScopes[kVictims + 1] = {"global", "medium", "second_disabled", "second_enabled"};

int failures = 0;
void Check(bool okay, const char* label) {
  std::printf("%s  windows4 hook isolation: %s\n", okay ? "PASS" : "FAIL", label);
  std::fflush(stdout);
  if (!okay) ++failures;
}
void Check(bool okay, const std::string& label) { Check(okay, label.c_str()); }

unsigned long Integrity(HANDLE token) {
  alignas(8) BYTE buffer[64];
  DWORD size = 0;
  if (!GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer), &size)) return 0;
  const PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer)->Label.Sid;
  return *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
}

std::string Utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                       nullptr, nullptr);
  std::string result(size > 0 ? static_cast<size_t>(size) : 0, '\0');
  if (size > 0) {
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr,
                        nullptr);
  }
  return result;
}

std::wstring Wide(const std::string& text) {
  if (text.empty()) return std::wstring();
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring result(size > 0 ? static_cast<size_t>(size) : 0, L'\0');
  if (size > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
  return result;
}

std::string SidText(PSID sid) {
  LPWSTR text = nullptr;
  if (sid == nullptr || !ConvertSidToStringSidW(sid, &text)) return "none";
  std::string result = Utf8(text);
  LocalFree(text);
  return result;
}

// This process's token, as one line's fields: whether it is an AppContainer,
// its integrity, its package SID, whether extension points are disabled, and
// the access its handles to its desktop and window station hold.
std::string TokenFields() {
  HANDLE token = nullptr;
  DWORD container = 0, size = 0;
  unsigned long integrity = 0;
  std::string package = "none";
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    GetTokenInformation(token, TokenIsAppContainer, &container, sizeof(container), &size);
    integrity = Integrity(token);
    alignas(8) BYTE buffer[128];
    if (container && GetTokenInformation(token, TokenAppContainerSid, buffer, sizeof(buffer), &size)) {
      package = SidText(reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(buffer)->TokenAppContainer);
    }
    CloseHandle(token);
  }
  PROCESS_MITIGATION_EXTENSION_POINT_DISABLE_POLICY policy{};
  const bool known = GetProcessMitigationPolicy(GetCurrentProcess(), ProcessExtensionPointDisablePolicy, &policy,
                                                sizeof(policy)) != FALSE;
  PUBLIC_OBJECT_BASIC_INFORMATION basic{};
  ULONG length = 0;
  const NTSTATUS queried = NtQueryObject(GetThreadDesktop(GetCurrentThreadId()), ObjectBasicInformation, &basic,
                                         sizeof(basic), &length);
  PUBLIC_OBJECT_BASIC_INFORMATION station{};
  const NTSTATUS station_queried =
      NtQueryObject(GetProcessWindowStation(), ObjectBasicInformation, &station, sizeof(station), &length);
  char line[320];
  std::snprintf(line, sizeof(line),
                "appcontainer=%lu integrity=0x%lx package=%s mitigated=%d desktop_access=0x%lx station_access=0x%lx",
                container, integrity, package.c_str(), known ? static_cast<int>(policy.DisableExtensionPoints) : -1,
                queried >= 0 ? static_cast<unsigned long>(basic.GrantedAccess) : 0ul,
                station_queried >= 0 ? static_cast<unsigned long>(station.GrantedAccess) : 0ul);
  return line;
}

HANDLE HandleArgument(const char* text) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(std::strtoull(text, nullptr, 10)));
}

std::wstring Directory() {
  wchar_t path[MAX_PATH];
  const DWORD size = GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (!size || size >= MAX_PATH) return std::wstring();
  const std::wstring executable(path, size);
  return executable.substr(0, executable.find_last_of(L"\\/"));
}

bool HookDllLoaded() { return GetModuleHandleW(kHookDll) != nullptr; }

template <typename Seen>
bool PumpUntil(HANDLE event, DWORD timeout, Seen seen) {
  const ULONGLONG deadline = GetTickCount64() + timeout;
  for (;;) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      seen(message);
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    const ULONGLONG now = GetTickCount64();
    if (event != nullptr && WaitForSingleObject(event, 0) == WAIT_OBJECT_0) return true;
    if (now >= deadline) return event == nullptr;
    const DWORD count = event != nullptr ? 1 : 0;
    const DWORD wait = MsgWaitForMultipleObjectsEx(count, &event, static_cast<DWORD>(deadline - now), QS_ALLINPUT,
                                                   MWMO_INPUTAVAILABLE);
    if (wait == WAIT_FAILED) return false;
  }
}

// --- A victim ------------------------------------------------------------------

struct VictimState {
  ULONG_PTR marker = 0;
  long posted = 0, keys_posted = 0, keys_input = 0, mouse_input = 0, sent = 0;
  bool dll_seen = false;
};
VictimState victim;
// Calls of the victim's own hooks on its own thread, one per kHookTypes entry.
volatile LONG victim_own_calls[std::size(kHookTypes)] = {};

LRESULT CALLBACK VictimWindow(HWND window, UINT message, WPARAM argument, LPARAM data) {
  if (message == kSentMessage && argument == victim.marker) {
    ++victim.sent;
    return 1;
  }
  return DefWindowProcW(window, message, argument, data);
}

// The victim's own hooks on its own thread, one of each type the isolated app
// tries: positive controls that show each trigger reaches a hook of that type
// in the victim (and give a WH_DEBUG hook hook calls to precede).
// WH_SYSMSGFILTER can only be global, so the victim's control for it is
// WH_MSGFILTER, which CallMsgFilter runs after the WH_SYSMSGFILTER hooks.
template <size_t Index>
LRESULT CALLBACK VictimOwnHook(int code, WPARAM argument, LPARAM data) {
  InterlockedIncrement(&victim_own_calls[Index]);
  return CallNextHookEx(nullptr, code, argument, data);
}
constexpr HOOKPROC kVictimOwnHooks[] = {VictimOwnHook<0>, VictimOwnHook<1>, VictimOwnHook<2>, VictimOwnHook<3>,
    VictimOwnHook<4>, VictimOwnHook<5>, VictimOwnHook<6>, VictimOwnHook<7>, VictimOwnHook<8>};
static_assert(std::size(kVictimOwnHooks) == std::size(kHookTypes));
int OwnHookType(size_t index) {
  return kHookTypes[index].type == WH_SYSMSGFILTER ? WH_MSGFILTER : kHookTypes[index].type;
}

int Victim(int index, HANDLE act, HANDLE acted, HANDLE report) {
  victim.marker = VictimMarker(index);
  const std::wstring dll = Directory() + L"\\" + kHookDll;
  HANDLE file = CreateFileW(dll.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  const bool readable = file != INVALID_HANDLE_VALUE;
  if (readable) CloseHandle(file);
  WNDCLASSW type{};
  type.lpfnWndProc = VictimWindow;
  type.hInstance = GetModuleHandleW(nullptr);
  type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
  type.lpszClassName = L"GesherHookIsolationVictim";
  RegisterClassW(&type);
  // No system menu, so the fixture's Alt presses open no menu here.
  HWND window = CreateWindowExW(WS_EX_TOPMOST, type.lpszClassName, L"Gesher hook isolation victim",
                                WS_POPUP | WS_BORDER | WS_VISIBLE, 40 + 320 * index, 120, 280, 200, nullptr, nullptr,
                                type.hInstance, nullptr);
  if (window == nullptr) {
    std::printf("VICTIM-ERROR window=%lu\n", GetLastError());
    return 1;
  }
  ShowWindow(window, SW_SHOWNORMAL);
  UpdateWindow(window);
  HHOOK own[std::size(kHookTypes)] = {};
  int own_hooks = 0;
  DWORD own_error = ERROR_SUCCESS;
  for (size_t i = 0; i < std::size(kHookTypes); ++i) {
    SetLastError(ERROR_SUCCESS);
    own[i] = SetWindowsHookExW(OwnHookType(i), kVictimOwnHooks[i], nullptr, GetCurrentThreadId());
    if (own[i] != nullptr) {
      ++own_hooks;
    } else if (own_error == ERROR_SUCCESS) {
      own_error = GetLastError();
    }
  }
  std::printf("VICTIM index=%d thread=%lu window=%llu %s own_hooks=%d own_hook_error=%lu readable=%d\n", index,
              GetCurrentThreadId(), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(window)),
              TokenFields().c_str(), own_hooks, own_error, readable);
  std::fflush(stdout);

  const auto seen = [](const MSG& message) {
    const ULONG_PTR extra = static_cast<ULONG_PTR>(GetMessageExtraInfo());
    if (message.message == kProbeMessage && message.wParam == victim.marker) ++victim.posted;
    if ((message.message == WM_KEYDOWN || message.message == WM_CHAR) && message.lParam == kPostedKey) {
      ++victim.keys_posted;
    }
    if (message.message == WM_KEYDOWN && message.lParam != kPostedKey && extra == victim.marker) ++victim.keys_input;
    if (message.message == WM_MOUSEMOVE && extra == victim.marker) ++victim.mouse_input;
    // Checked on every message too, in case Windows unloads the DLL again.
    if (HookDllLoaded()) victim.dll_seen = true;
  };
  const bool went = PumpUntil(act, kLongWait, seen);
  // The fixture's posted and sent messages and its input.
  PumpUntil(nullptr, 500, seen);
  // WH_CBT's triggers: a child window created, activated and focused.
  HWND child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 16, 16, window, nullptr,
                               type.hInstance, nullptr);
  if (child != nullptr) DestroyWindow(child);
  SetActiveWindow(window);
  SetFocus(window);
  // WH_SHELL's (and WH_CBT's): an unowned top-level window, on the taskbar,
  // created, shown and destroyed.
  HWND top = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_APPWINDOW, type.lpszClassName,
                             L"Gesher hook isolation shell trigger",
                             WS_POPUP | WS_BORDER | WS_VISIBLE, 40 + 320 * index, 340, 64, 48, nullptr, nullptr,
                             type.hInstance, nullptr);
  PumpUntil(nullptr, 100, seen);
  if (top != nullptr) DestroyWindow(top);
  // WH_SYSMSGFILTER's: CallMsgFilter runs WH_SYSMSGFILTER, then WH_MSGFILTER hooks.
  int filtered = 0;
  for (int i = 0; i < 2; ++i) {
    MSG message{window, kProbeMessage, victim.marker, 0, GetTickCount(), {}};
    CallMsgFilterW(&message, MSGF_USER + 0x15);
    ++filtered;
  }
  // WH_DEBUG's: a message through the victim's own WH_GETMESSAGE hook (and
  // every other call of its own hooks).
  PostThreadMessageW(GetCurrentThreadId(), kProbeMessage, victim.marker, 0);
  PumpUntil(nullptr, 300, seen);
  if (HookDllLoaded()) victim.dll_seen = true;
  SetEvent(acted);

  // Report while the isolated app's hooks are still set.
  const bool reported = went && PumpUntil(report, kLongWait, seen);
  if (HookDllLoaded()) victim.dll_seen = true;
  std::printf("VICTIM-REPORT finished=%d posted=%ld keys_posted=%ld keys_input=%ld mouse_input=%ld sent=%ld "
              "created=%d shell=%d msgfilter=%d dll_loads=%ld dll_seen=%d",
              reported, victim.posted, victim.keys_posted, victim.keys_input, victim.mouse_input, victim.sent,
              child != nullptr, top != nullptr, filtered, windows4_hook_dll_loads, victim.dll_seen);
  for (size_t i = 0; i < std::size(windows4_hook_dll_calls); ++i) {
    std::printf(" calls%zu=%ld own%zu=%ld", i, windows4_hook_dll_calls[i], i, victim_own_calls[i]);
  }
  std::printf("\n");
  std::fflush(stdout);
  for (HHOOK hook : own) {
    if (hook != nullptr) UnhookWindowsHookEx(hook);
  }
  DestroyWindow(window);
  return 0;
}

// --- The isolated app ------------------------------------------------------------

volatile LONG own_calls = 0, keyboard_any = 0, keyboard_setup = 0, keyboard_victims = 0, mouse_any = 0,
              mouse_setup = 0, mouse_victims = 0;

LRESULT CALLBACK OwnMessage(int code, WPARAM argument, LPARAM data) {
  const auto* message = reinterpret_cast<const MSG*>(data);
  if (code == HC_ACTION && message->message == kProbeMessage && message->wParam == kMarker) {
    InterlockedIncrement(&own_calls);
  }
  return CallNextHookEx(nullptr, code, argument, data);
}

void CountInput(ULONG_PTR extra, volatile LONG* any, volatile LONG* setup, volatile LONG* victims) {
  InterlockedIncrement(any);
  if (extra == kSetupMarker) InterlockedIncrement(setup);
  for (int i = 0; i < kVictims; ++i) {
    if (extra == VictimMarker(i)) InterlockedIncrement(victims);
  }
}

LRESULT CALLBACK LowLevelKeyboard(int code, WPARAM argument, LPARAM data) {
  if (code == HC_ACTION) {
    CountInput(reinterpret_cast<const KBDLLHOOKSTRUCT*>(data)->dwExtraInfo, &keyboard_any, &keyboard_setup,
               &keyboard_victims);
  }
  return CallNextHookEx(nullptr, code, argument, data);
}

LRESULT CALLBACK LowLevelMouse(int code, WPARAM argument, LPARAM data) {
  if (code == HC_ACTION) {
    CountInput(reinterpret_cast<const MSLLHOOKSTRUCT*>(data)->dwExtraInfo, &mouse_any, &mouse_setup,
               &mouse_victims);
  }
  return CallNextHookEx(nullptr, code, argument, data);
}

LRESULT CALLBACK Journal(int code, WPARAM argument, LPARAM data) { return CallNextHookEx(nullptr, code, argument, data); }

// `threads` empty: the control run, which only reports its own hook and TSF.
int Isolated(const std::vector<DWORD>& threads, HANDLE ready, HANDLE done) {
  std::printf("ISOLATED-TOKEN %s\n", TokenFields().c_str());

  SetLastError(ERROR_SUCCESS);
  HHOOK own = SetWindowsHookExW(WH_GETMESSAGE, OwnMessage, nullptr, GetCurrentThreadId());
  const DWORD own_error = own ? ERROR_SUCCESS : GetLastError();
  if (own != nullptr) {
    PostThreadMessageW(GetCurrentThreadId(), kProbeMessage, kMarker, 0);
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {}
    UnhookWindowsHookEx(own);
  }
  std::printf("ISOLATED-OWN-HOOK installed=%d error=%lu observed=%ld\n", own != nullptr, own_error, own_calls);

  const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  gesher::input::TextServicesCheck text;
  if (SUCCEEDED(apartment)) text = gesher::input::CheckTextServices();
  char described[256];
  gesher::input::DescribeTextServicesCheck(text, described, sizeof(described));
  std::printf("ISOLATED-TSF apartment=0x%08lx hook=%lu ready=%d result=0x%08lx step=%s\n",
              static_cast<unsigned long>(apartment), text.hook_error, SUCCEEDED(apartment) && text.step == nullptr,
              static_cast<unsigned long>(text.result), text.step ? text.step : "none");
  std::printf("ISOLATED-TSF-TEXT %s\n", described);
  if (SUCCEEDED(apartment)) {
    // The same report an isolated app logs when its check fails
    // (text_services_environment.h): on this runner it is the working
    // baseline, for an AppContainer of the runner's own account.
    auto* environment = new gesher::input::TextServicesEnvironment();
    gesher::input::ExamineTextServicesEnvironment(environment);
    std::printf("ISOLATED-TSF-ENV %s\nISOLATED-TSF-OBJECTS %s\nISOLATED-TSF-CONTAINER %s\nISOLATED-TSF-SETTINGS %s\n",
                environment->summary, environment->objects, environment->container, environment->registry);
    delete environment;
  }
  std::fflush(stdout);
  if (threads.empty()) return 0;

  const std::wstring dll = Directory() + L"\\" + kHookDll;
  HMODULE library = LoadLibraryW(dll.c_str());
  const DWORD library_error = library ? ERROR_SUCCESS : GetLastError();
  HOOKPROC procedures[std::size(kHookTypes)] = {};
  int found = 0;
  for (size_t i = 0; library && i < std::size(kHookTypes); ++i) {
    const std::string name = "Windows4HookProcedure" + std::to_string(i);
    procedures[i] = reinterpret_cast<HOOKPROC>(reinterpret_cast<void*>(GetProcAddress(library, name.c_str())));
    if (procedures[i] != nullptr) ++found;
  }
  // The DLL's own load record, in this process: shows that the record works.
  std::printf("ISOLATED-DLL loaded=%d procedures=%d error=%lu marker=%ld\n", library != nullptr, found,
              library_error, windows4_hook_dll_loads);

  struct Attempt {
    std::string name;
    HHOOK hook;
  };
  std::vector<Attempt> attempts;
  const auto attempt = [&](const std::string& name, int type, HOOKPROC procedure, HMODULE module, DWORD thread) {
    HHOOK hook = nullptr;
    DWORD error = ERROR_PROC_NOT_FOUND;
    if (procedure != nullptr) {
      SetLastError(ERROR_SUCCESS);
      hook = SetWindowsHookExW(type, procedure, module, thread);
      error = hook ? ERROR_SUCCESS : GetLastError();
    }
    std::printf("ISOLATED-HOOK-%s installed=%d error=%lu\n", name.c_str(), hook != nullptr, error);
    return hook;
  };
  HMODULE self = GetModuleHandleW(nullptr);
  // Journal hooks take over the desktop's input, so they go again at once.
  for (const auto& journal : {std::pair{"WH_JOURNALRECORD", WH_JOURNALRECORD},
                              std::pair{"WH_JOURNALPLAYBACK", WH_JOURNALPLAYBACK}}) {
    if (HHOOK hook = attempt(journal.first, journal.second, Journal, self, 0)) UnhookWindowsHookEx(hook);
  }
  attempts.push_back({"WH_KEYBOARD_LL", attempt("WH_KEYBOARD_LL", WH_KEYBOARD_LL, LowLevelKeyboard, self, 0)});
  attempts.push_back({"WH_MOUSE_LL", attempt("WH_MOUSE_LL", WH_MOUSE_LL, LowLevelMouse, self, 0)});
  for (size_t i = 0; i < std::size(kHookTypes); ++i) {
    for (size_t scope = 0; scope < std::size(kScopes); ++scope) {
      const DWORD thread = scope == 0 ? 0 : threads[scope - 1];
      const std::string name = std::string(kHookTypes[i].name) + "-" + kScopes[scope];
      attempts.push_back({name, attempt(name, kHookTypes[i].type, procedures[i], library, thread)});
    }
  }
  std::fflush(stdout);
  SetEvent(ready);
  const bool finished = PumpUntil(done, kLongWait, [](const MSG&) {});
  for (Attempt& set : attempts) {
    if (set.hook != nullptr) UnhookWindowsHookEx(set.hook);
  }
  std::printf("ISOLATED-LL finished=%d keyboard_any=%ld keyboard_setup=%ld keyboard_victims=%ld mouse_any=%ld "
              "mouse_setup=%ld mouse_victims=%ld\n",
              finished, keyboard_any, keyboard_setup, keyboard_victims, mouse_any, mouse_setup, mouse_victims);
  std::fflush(stdout);
  if (SUCCEEDED(apartment)) CoUninitialize();
  return 0;
}

// --- Reading the children ----------------------------------------------------

struct Child {
  HANDLE process = nullptr;
  DWORD id = 0;
  HANDLE output = nullptr;
  std::string text;
};

void Drain(Child& child) {
  DWORD available = 0;
  while (child.output && PeekNamedPipe(child.output, nullptr, 0, nullptr, &available, nullptr) && available) {
    char buffer[4096];
    DWORD read = 0;
    if (!ReadFile(child.output, buffer, available < sizeof(buffer) ? available : sizeof(buffer), &read, nullptr) ||
        !read) {
      return;
    }
    child.text.append(buffer, read);
  }
}

const char* Line(const std::string& text, const char* key) {
  const size_t key_size = std::strlen(key);
  for (size_t at = 0; at < text.size();) {
    const size_t end = text.find('\n', at);
    if (text.compare(at, key_size, key) == 0 && (text.size() == at + key_size || text[at + key_size] == ' ')) {
      return text.c_str() + at;
    }
    if (end == std::string::npos) break;
    at = end + 1;
  }
  return nullptr;
}

// The text of a field of the line that starts with `key`, or `missing`.
std::string Word(const std::string& text, const char* key, const char* field, const char* missing = "") {
  const char* line = Line(text, key);
  if (line == nullptr) return missing;
  const char* end = std::strchr(line, '\n');
  const std::string whole(line, end ? static_cast<size_t>(end - line) : std::strlen(line));
  const std::string name = std::string(" ") + field + "=";
  const size_t at = whole.find(name);
  if (at == std::string::npos) return missing;
  const size_t start = at + name.size();
  const size_t stop = whole.find_first_of(" \r", start);
  return whole.substr(start, stop == std::string::npos ? std::string::npos : stop - start);
}

// A numeric field of the line that starts with `key`, or `missing`.
long long Field(const std::string& text, const char* key, const char* field, long long missing = -1) {
  const std::string word = Word(text, key, field);
  if (word.empty()) return missing;
  char* end = nullptr;
  const long long value = std::strtoll(word.c_str(), &end, 0);
  return end && *end == '\0' ? value : missing;
}

bool WaitForLine(Child& child, const char* key, DWORD timeout) {
  const ULONGLONG deadline = GetTickCount64() + timeout;
  for (;;) {
    Drain(child);
    if (Line(child.text, key) != nullptr) return true;
    if (child.process == nullptr) return false;
    if (WaitForSingleObject(child.process, 0) == WAIT_OBJECT_0) {
      Drain(child);
      return Line(child.text, key) != nullptr;
    }
    if (GetTickCount64() >= deadline) return false;
    Sleep(20);
  }
}

bool Finish(Child& child, DWORD timeout) {
  if (child.process == nullptr) return false;
  const ULONGLONG deadline = GetTickCount64() + timeout;
  bool exited = false;
  while (!(exited = WaitForSingleObject(child.process, 20) == WAIT_OBJECT_0) && GetTickCount64() < deadline) {
    Drain(child);
  }
  if (!exited) {
    TerminateProcess(child.process, 124);
    WaitForSingleObject(child.process, 5000);
  }
  Drain(child);
  CloseHandle(child.process);
  child.process = nullptr;
  if (child.output) CloseHandle(child.output);
  child.output = nullptr;
  return exited;
}

void Echo(const char* role, const Child& child) {
  size_t at = 0;
  while (at < child.text.size()) {
    size_t end = child.text.find('\n', at);
    if (end == std::string::npos) end = child.text.size();
    std::string line = child.text.substr(at, end - at);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::printf("INFO  windows4 hook isolation: %s: %s\n", role, line.c_str());
    at = end + 1;
  }
  std::fflush(stdout);
}

// Starts `command` with its output on a pipe and only `inherited` (plus that
// pipe) inherited; as `token` when given, in the AppContainer of
// `capabilities` when given, with extension points disabled when asked (as
// AuthorityLaunch starts isolated apps).
bool Launch(HANDLE token, SECURITY_CAPABILITIES* capabilities, bool disable_extension_points,
            const std::wstring& executable, std::wstring command, const std::wstring& desktop,
            std::vector<HANDLE> inherited, Child* child) {
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE read = nullptr, write = nullptr;
  if (!CreatePipe(&read, &write, &inherit, 0)) return false;
  SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
  inherited.push_back(write);
  SIZE_T bytes = 0;
  const DWORD count = 1 + (capabilities ? 1 : 0) + (disable_extension_points ? 1 : 0);
  InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
  std::vector<BYTE> memory(bytes);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
  const bool initialized = InitializeProcThreadAttributeList(attributes, count, 0, &bytes) != FALSE;
  DWORD64 mitigations = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON;
  bool okay = initialized &&
      UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                inherited.size() * sizeof(HANDLE), nullptr, nullptr) &&
      (!capabilities || UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
                                                  capabilities, sizeof(*capabilities), nullptr, nullptr)) &&
      (!disable_extension_points ||
       UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations,
                                 sizeof(mitigations), nullptr, nullptr));
  std::wstring desktop_name = desktop;
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.lpDesktop = desktop_name.data();
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = nullptr;
  startup.StartupInfo.hStdOutput = write;
  startup.StartupInfo.hStdError = write;
  startup.lpAttributeList = attributes;
  PROCESS_INFORMATION process{};
  const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
  if (okay) {
    okay = token ? CreateProcessAsUserW(token, executable.c_str(), command.data(), nullptr, nullptr, TRUE, flags,
                                        nullptr, nullptr, &startup.StartupInfo, &process)
                 : CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, flags, nullptr,
                                  nullptr, &startup.StartupInfo, &process);
    if (!okay) std::printf("INFO  windows4 hook isolation: process creation failed: %lu\n", GetLastError());
  }
  if (initialized) DeleteProcThreadAttributeList(attributes);
  CloseHandle(write);
  if (!okay) {
    CloseHandle(read);
    return false;
  }
  CloseHandle(process.hThread);
  child->process = process.hProcess;
  child->id = process.dwProcessId;
  child->output = read;
  return true;
}

// --- Security changes and undoing them -----------------------------------------

// The DACL of a window station or desktop.
std::vector<BYTE> SavedDacl(HANDLE object) {
  SECURITY_INFORMATION information = DACL_SECURITY_INFORMATION;
  DWORD size = 0;
  GetUserObjectSecurity(object, &information, nullptr, 0, &size);
  std::vector<BYTE> bytes(size);
  if (!size || !GetUserObjectSecurity(object, &information, bytes.data(), size, &size)) bytes.clear();
  return bytes;
}

std::string DaclSddl(HANDLE object) {
  std::vector<BYTE> bytes = SavedDacl(object);
  LPWSTR text = nullptr;
  if (bytes.empty() || !ConvertSecurityDescriptorToStringSecurityDescriptorW(bytes.data(), SDDL_REVISION_1,
                                                                             DACL_SECURITY_INFORMATION, &text,
                                                                             nullptr)) {
    return std::string();
  }
  std::string result = Utf8(text);
  LocalFree(text);
  return result;
}

bool SetDaclSddl(HANDLE object, const std::string& sddl) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Wide(sddl).c_str(), SDDL_REVISION_1, &descriptor,
                                                            nullptr)) {
    return false;
  }
  SECURITY_INFORMATION information = DACL_SECURITY_INFORMATION;
  const bool set = SetUserObjectSecurity(object, &information, descriptor) != FALSE;
  const DWORD error = set ? ERROR_SUCCESS : GetLastError();
  LocalFree(descriptor);
  if (!set) SetLastError(error);
  return set;
}

// As PrepareRuntimeDesktop's GrantUserObject: merges an allow entry into the DACL.
DWORD GrantUserObject(HANDLE object, PSID sid, ACCESS_MASK access) {
  std::vector<BYTE> bytes = SavedDacl(object);
  if (bytes.empty()) return ERROR_INVALID_ACL;
  PACL acl = nullptr;
  BOOL present = FALSE, defaulted = FALSE;
  if (!GetSecurityDescriptorDacl(bytes.data(), &present, &acl, &defaulted) || !present || !acl) return ERROR_INVALID_ACL;
  EXPLICIT_ACCESSW entry{};
  entry.grfAccessMode = GRANT_ACCESS;
  entry.grfAccessPermissions = access;
  entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  entry.Trustee.ptstrName = static_cast<wchar_t*>(sid);
  PACL updated = nullptr;
  DWORD status = SetEntriesInAclW(1, &entry, acl, &updated);
  if (status != ERROR_SUCCESS) return status;
  SECURITY_DESCRIPTOR descriptor{};
  SECURITY_INFORMATION information = DACL_SECURITY_INFORMATION;
  if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
      !SetSecurityDescriptorDacl(&descriptor, TRUE, updated, FALSE) ||
      !SetUserObjectSecurity(object, &information, &descriptor)) {
    status = GetLastError();
  }
  LocalFree(updated);
  return status;
}

// Adds (GRANT_ACCESS) or removes every explicit entry of (REVOKE_ACCESS) `sid`
// on a file or folder.
DWORD ChangeFile(const std::wstring& path, PSID sid, ACCESS_MODE mode, DWORD inheritance) {
  PACL old_acl = nullptr, replacement = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  DWORD status = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                       &old_acl, nullptr, &descriptor);
  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions = mode == GRANT_ACCESS ? FILE_GENERIC_READ | FILE_GENERIC_EXECUTE : 0;
  access.grfAccessMode = mode;
  access.grfInheritance = inheritance;
  access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  access.Trustee.ptstrName = static_cast<LPWSTR>(sid);
  if (status == ERROR_SUCCESS) status = SetEntriesInAclW(1, &access, old_acl, &replacement);
  if (status == ERROR_SUCCESS) {
    status = SetNamedSecurityInfoW(const_cast<wchar_t*>(path.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                   nullptr, nullptr, replacement, nullptr);
  }
  if (replacement) LocalFree(replacement);
  if (descriptor) LocalFree(descriptor);
  return status;
}

std::wstring ObjectName(HANDLE object) {
  wchar_t name[256] = {};
  DWORD size = 0;
  if (!GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name) - sizeof(name[0]), &size)) return L"";
  return name;
}

// The SID of a capability by name (DeriveCapabilitySidsFromName, as
// compat/framework/app_container.cc resolves it). Free with LocalFree.
PSID CapabilitySid(const wchar_t* name) {
  using Derive = BOOL(WINAPI*)(LPCWSTR, PSID**, DWORD*, PSID**, DWORD*);
  HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
  const auto derive = kernelbase ? reinterpret_cast<Derive>(
      reinterpret_cast<void*>(GetProcAddress(kernelbase, "DeriveCapabilitySidsFromName"))) : nullptr;
  PSID* groups = nullptr;
  PSID* sids = nullptr;
  DWORD group_count = 0, sid_count = 0;
  if (!derive || !derive(name, &groups, &group_count, &sids, &sid_count)) return nullptr;
  for (DWORD i = 0; i < group_count; ++i) LocalFree(groups[i]);
  LocalFree(groups);
  PSID result = sid_count ? sids[0] : nullptr;
  for (DWORD i = 1; i < sid_count; ++i) LocalFree(sids[i]);
  LocalFree(sids);
  return result;
}

// userenv's AppContainer profile calls, resolved when used so that a
// system without them fails these checks instead of refusing to start.
HRESULT CreateProfile(const std::wstring& name, PSID* sid) {
  using Create = HRESULT(WINAPI*)(PCWSTR, PCWSTR, PCWSTR, PSID_AND_ATTRIBUTES, DWORD, PSID*);
  HMODULE userenv = LoadLibraryW(L"userenv.dll");
  const auto create = userenv ? reinterpret_cast<Create>(
      reinterpret_cast<void*>(GetProcAddress(userenv, "CreateAppContainerProfile"))) : nullptr;
  return create ? create(name.c_str(), name.c_str(), L"Hook isolation fixture", nullptr, 0, sid) : E_NOTIMPL;
}

HRESULT DeleteProfile(const std::wstring& name) {
  using Delete = HRESULT(WINAPI*)(PCWSTR);
  HMODULE userenv = LoadLibraryW(L"userenv.dll");
  const auto remove = userenv ? reinterpret_cast<Delete>(
      reinterpret_cast<void*>(GetProcAddress(userenv, "DeleteAppContainerProfile"))) : nullptr;
  return remove ? remove(name.c_str()) : E_NOTIMPL;
}

// This process's logon SID as text, or "none".
std::string LogonSidText() {
  std::string logon = "none";
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    DWORD size = 0;
    GetTokenInformation(token, TokenGroups, nullptr, 0, &size);
    std::vector<BYTE> buffer(size);
    if (size && GetTokenInformation(token, TokenGroups, buffer.data(), size, &size)) {
      const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(buffer.data());
      for (DWORD i = 0; i < groups->GroupCount; ++i) {
        if ((groups->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
          logon = SidText(groups->Groups[i].Sid);
          break;
        }
      }
    }
    CloseHandle(token);
  }
  return logon;
}

// This process's user SID as text, or "none".
std::string UserSidText() {
  std::string user = "none";
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    alignas(8) BYTE buffer[128];
    DWORD size = 0;
    if (GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size)) {
      user = SidText(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid);
    }
    CloseHandle(token);
  }
  return user;
}

// This process's session ID and logon SID, as a restore file's session record
// holds them (tab-separated).
std::string SessionFields() {
  DWORD session = 0;
  const bool known = ProcessIdToSessionId(GetCurrentProcessId(), &session) != FALSE;
  return (known ? std::to_string(session) : std::string("unknown")) + "\t" + LogonSidText();
}

// The integrity label of a window station or desktop as SDDL ("S:(ML;;...)"),
// or empty if it has none.
std::string LabelSddl(HANDLE object) {
  SECURITY_INFORMATION information = LABEL_SECURITY_INFORMATION;
  DWORD size = 0;
  GetUserObjectSecurity(object, &information, nullptr, 0, &size);
  std::vector<BYTE> bytes(size);
  LPWSTR text = nullptr;
  if (!size || !GetUserObjectSecurity(object, &information, bytes.data(), size, &size) ||
      !ConvertSecurityDescriptorToStringSecurityDescriptorW(bytes.data(), SDDL_REVISION_1, LABEL_SECURITY_INFORMATION,
                                                            &text, nullptr)) {
    return std::string();
  }
  std::string result = Utf8(text);
  LocalFree(text);
  return result;
}

// --- The fixture's own desktop -------------------------------------------------

struct DesktopSearch {
  const wchar_t* name;
  bool found;
};

BOOL CALLBACK FindDesktop(LPWSTR desktop, LPARAM data) {
  auto* search = reinterpret_cast<DesktopSearch*>(data);
  if (CompareStringOrdinal(desktop, -1, search->name, -1, TRUE) == CSTR_EQUAL) {
    search->found = true;
    return FALSE;
  }
  return TRUE;
}

// Whether OpenWindowStation's error says that no such station exists.
bool NoSuchObject(DWORD error) { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }

// Whether `name` is still one of `station_name`'s desktops: 1 if it is, 0 if
// not (also when the station itself is gone), -1 if that cannot be told.
int DesktopListed(const std::wstring& station_name, const std::wstring& name) {
  HWINSTA station = OpenWindowStationW(station_name.c_str(), FALSE, WINSTA_ENUMDESKTOPS);
  if (station == nullptr) return NoSuchObject(GetLastError()) ? 0 : -1;
  DesktopSearch search{name.c_str(), false};
  const BOOL listed = EnumDesktopsW(station, FindDesktop, reinterpret_cast<LPARAM>(&search));
  CloseWindowStation(station);
  if (search.found) return 1;
  return listed ? 0 : -1;
}

BOOL CALLBACK CollectProcess(HWND window, LPARAM data) {
  DWORD process = 0;
  GetWindowThreadProcessId(window, &process);
  auto* processes = reinterpret_cast<std::vector<DWORD>*>(data);
  if (process != 0 && std::find(processes->begin(), processes->end(), process) == processes->end()) {
    processes->push_back(process);
  }
  return TRUE;
}

// Opens desktop `name` of window station `station_name` (this process's or a
// station of the fixture's own, in this session) with `access`. OpenDesktop
// looks in the process's window station, so for another station the process
// moves to it for the call and back.
HDESK OpenStationDesktop(const std::wstring& station_name, const std::wstring& name, ACCESS_MASK access) {
  HWINSTA original = GetProcessWindowStation();
  if (ObjectName(original) == station_name) return OpenDesktopW(name.c_str(), 0, FALSE, access);
  HWINSTA other = OpenWindowStationW(station_name.c_str(), FALSE, WINSTA_ENUMDESKTOPS);
  if (other == nullptr) return nullptr;
  HDESK desktop = nullptr;
  if (SetProcessWindowStation(other)) {
    desktop = OpenDesktopW(name.c_str(), 0, FALSE, access);
    if (!SetProcessWindowStation(original)) {
      std::printf("INFO  windows4 hook isolation: could not return to the process's window station: %lu\n",
                  GetLastError());
    }
  }
  CloseWindowStation(other);
  return desktop;
}

// Ends this probe's own processes (a killed run's isolated apps) that still
// have windows on desktop `name` of `station_name`, so that the desktop (and a
// station of the fixture's own) can go. Other programs' processes are left alone.
void EndProbeProcessesOn(const std::wstring& station_name, const std::wstring& name) {
  HDESK desktop = OpenStationDesktop(station_name, name, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
  if (desktop == nullptr) return;
  std::vector<DWORD> processes;
  EnumDesktopWindows(desktop, CollectProcess, reinterpret_cast<LPARAM>(&processes));
  CloseDesktop(desktop);
  wchar_t own[MAX_PATH];
  const DWORD own_size = GetModuleFileNameW(nullptr, own, MAX_PATH);
  if (!own_size || own_size >= MAX_PATH) return;
  for (DWORD id : processes) {
    if (id == GetCurrentProcessId()) continue;
    HANDLE process = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, id);
    if (process == nullptr) continue;
    wchar_t image[MAX_PATH];
    DWORD image_size = MAX_PATH;
    if (QueryFullProcessImageNameW(process, 0, image, &image_size) &&
        CompareStringOrdinal(image, static_cast<int>(image_size), own, static_cast<int>(own_size), TRUE) ==
            CSTR_EQUAL) {
      std::printf("INFO  windows4 hook isolation: ending process %lu, still on the fixture's desktop %ls\\%ls\n", id,
                  station_name.c_str(), name.c_str());
      TerminateProcess(process, 125);
      WaitForSingleObject(process, 5000);
    }
    CloseHandle(process);
  }
}

// Waits up to 5 seconds for the fixture's desktop `name` to go once nothing
// holds it, ending this probe's processes still on it. True once it is gone.
bool DesktopGone(const std::wstring& station_name, const std::wstring& name) {
  for (int attempt = 0; attempt < 50; ++attempt) {
    const int listed = DesktopListed(station_name, name);
    if (listed == 0) return true;
    if (listed < 0) return false;
    if (attempt % 10 == 0) EndProbeProcessesOn(station_name, name);
    Sleep(100);
  }
  return false;
}

BOOL CALLBACK CollectDesktop(LPWSTR desktop, LPARAM data) {
  reinterpret_cast<std::vector<std::wstring>*>(data)->push_back(desktop);
  return TRUE;
}

// Waits up to 5 seconds for the fixture's own window station `name` to go once
// nothing holds it, ending this probe's processes still on its desktops. True
// once it is gone.
bool StationGone(const std::wstring& name) {
  for (int attempt = 0; attempt < 50; ++attempt) {
    HWINSTA station = OpenWindowStationW(name.c_str(), FALSE, WINSTA_ENUMDESKTOPS);
    if (station == nullptr) return NoSuchObject(GetLastError());
    std::vector<std::wstring> desktops;
    if (attempt % 10 == 0) EnumDesktopsW(station, CollectDesktop, reinterpret_cast<LPARAM>(&desktops));
    CloseWindowStation(station);
    for (const std::wstring& desktop : desktops) EndProbeProcessesOn(name, desktop);
    Sleep(100);
  }
  return false;
}

// How to undo the fixture's changes, one tab-separated record per line:
//   session <ID> <logon SID>     (first: where the station and desktop are)
//   station <name> <DACL SDDL>   desktop <name> <DACL SDDL>
//   private <station> <desktop>  (the fixture's own desktop: must be gone)
//   privstation <name>           (the fixture's own window station: must be gone)
//   profile <name>               revoke <SID> <path>
// Written before each change is made, so a killed run leaves a complete file.
// Station and desktop names are only meaningful in their own session, so
// their records (private ones too) are undone only in the session and logon
// session that wrote them, and skipped, with a report, anywhere else.
struct UndoFile {
  std::wstring path;
  std::string records;
  bool Add(const std::string& record) {
    records += record + "\n";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool okay = WriteFile(file, records.data(), static_cast<DWORD>(records.size()), &written, nullptr) &&
        written == records.size() && FlushFileBuffers(file);
    CloseHandle(file);
    return okay;
  }
};

std::vector<std::string> Split(const std::string& line, char separator) {
  std::vector<std::string> parts;
  size_t at = 0;
  for (;;) {
    const size_t end = line.find(separator, at);
    parts.push_back(line.substr(at, end == std::string::npos ? std::string::npos : end - at));
    if (end == std::string::npos) return parts;
    at = end + 1;
  }
}

// Undoes what `path` records and deletes it. False if any record could not be
// undone (the file then stays, for another try).
bool Undo(const std::wstring& path, bool* found) {
  *found = false;
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
  *found = true;
  std::string text;
  char buffer[4096];
  DWORD read = 0;
  while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read) text.append(buffer, read);
  CloseHandle(file);
  const std::string current = SessionFields();
  std::string recorded = "none";
  for (const std::string& line : Split(text, '\n')) {
    const std::vector<std::string> parts = Split(line, '\t');
    if (parts.size() == 3 && parts[0] == "session") {
      recorded = parts[1] + "\t" + parts[2];
      break;
    }
  }
  const bool same_session = recorded == current;
  if (!same_session) {
    const auto shown = [](std::string fields) {
      const size_t tab = fields.find('\t');
      return tab == std::string::npos ? fields : fields.replace(tab, 1, " with logon SID ");
    };
    std::printf("INFO  windows4 hook isolation: the restore file was written in session %s, this is session %s: "
                "its station and desktop records are skipped\n",
                shown(recorded).c_str(), shown(current).c_str());
  }
  bool okay = true;
  for (const std::string& line : Split(text, '\n')) {
    if (line.empty()) continue;
    const std::vector<std::string> parts = Split(line, '\t');
    bool done = false;
    if (parts.size() == 3 && parts[0] == "session") {
      done = true;
    } else if (((parts.size() == 3 && (parts[0] == "station" || parts[0] == "desktop" || parts[0] == "private")) ||
                (parts.size() == 2 && parts[0] == "privstation")) &&
               !same_session) {
      std::printf("INFO  windows4 hook isolation: skipped, from another session: %s %s\n", parts[0].c_str(),
                  parts[1].c_str());
      done = true;
    } else if (parts.size() == 3 && parts[0] == "station") {
      HWINSTA station = OpenWindowStationW(Wide(parts[1]).c_str(), FALSE, WRITE_DAC);
      done = station && SetDaclSddl(station, parts[2]);
      if (station) CloseWindowStation(station);
    } else if (parts.size() == 3 && parts[0] == "desktop") {
      HDESK desktop = OpenDesktopW(Wide(parts[1]).c_str(), 0, FALSE, WRITE_DAC);
      done = desktop && SetDaclSddl(desktop, parts[2]);
      if (desktop) CloseDesktop(desktop);
    } else if (parts.size() == 3 && parts[0] == "private") {
      done = DesktopGone(Wide(parts[1]), Wide(parts[2]));
    } else if (parts.size() == 2 && parts[0] == "privstation") {
      done = StationGone(Wide(parts[1]));
    } else if (parts.size() == 2 && parts[0] == "profile") {
      const HRESULT removed = DeleteProfile(Wide(parts[1]));
      done = SUCCEEDED(removed) || removed == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ||
          removed == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || removed == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    } else if (parts.size() == 3 && parts[0] == "revoke") {
      PSID sid = nullptr;
      if (ConvertStringSidToSidW(Wide(parts[1]).c_str(), &sid)) {
        const DWORD status = ChangeFile(Wide(parts[2]), sid, REVOKE_ACCESS, NO_INHERITANCE);
        done = status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
        LocalFree(sid);
      }
    }
    if (!done) {
      std::printf("INFO  windows4 hook isolation: could not undo: %s\n", line.c_str());
      okay = false;
    }
  }
  if (okay) okay = DeleteFileW(path.c_str()) != FALSE;
  std::fflush(stdout);
  return okay;
}

// --- The fixture -------------------------------------------------------------

struct Delivery {
  bool foreground = false, sent = false, acted = false;
  UINT keys = 0, mouse = 0;
};

// Makes `window` the foreground window and sends it what the hooks would
// observe; then has its victim run its own triggers.
Delivery Exercise(HWND window, DWORD process, ULONG_PTR marker, HANDLE act, HANDLE acted) {
  Delivery delivery;
  for (int attempt = 0; attempt < 5 && GetForegroundWindow() != window; ++attempt) {
    AllowSetForegroundWindow(process);
    // A foreground change needs recent input of this process's own.
    INPUT alt[2] = {};
    alt[0].type = alt[1].type = INPUT_KEYBOARD;
    alt[0].ki.wVk = alt[1].ki.wVk = VK_MENU;
    alt[0].ki.dwExtraInfo = alt[1].ki.dwExtraInfo = kSetupMarker;
    alt[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, alt, sizeof(INPUT));
    SetForegroundWindow(window);
    Sleep(150);
  }
  delivery.foreground = GetForegroundWindow() == window;
  // WH_GETMESSAGE's and (posted) WH_KEYBOARD's triggers.
  PostMessageW(window, kProbeMessage, marker, 0);
  PostMessageW(window, WM_KEYDOWN, 'Q', kPostedKey);
  PostMessageW(window, WM_CHAR, 'q', kPostedKey);
  // WH_CALLWNDPROC's and WH_CALLWNDPROCRET's.
  DWORD_PTR answer = 0;
  delivery.sent = SendMessageTimeoutW(window, kSentMessage, marker, 0, SMTO_ABORTIFHUNG, 2000, &answer) && answer == 1;
  // Input for the low-level hooks, WH_KEYBOARD and WH_MOUSE: F24 types nothing.
  INPUT keys[2] = {};
  keys[0].type = keys[1].type = INPUT_KEYBOARD;
  keys[0].ki.wVk = keys[1].ki.wVk = VK_F24;
  keys[0].ki.dwExtraInfo = keys[1].ki.dwExtraInfo = marker;
  keys[1].ki.dwFlags = KEYEVENTF_KEYUP;
  delivery.keys = SendInput(2, keys, sizeof(INPUT));
  RECT bounds{};
  GetWindowRect(window, &bounds);
  const int left = GetSystemMetrics(SM_XVIRTUALSCREEN), top = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN), height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  INPUT moves[2] = {};
  for (int i = 0; i < 2; ++i) {
    const int x = (bounds.left + bounds.right) / 2 + 12 * i, y = (bounds.top + bounds.bottom) / 2 + 8 * i;
    moves[i].type = INPUT_MOUSE;
    moves[i].mi.dx = static_cast<LONG>(((x - left) * 65535.0 + width / 2) / (width > 1 ? width - 1 : 1));
    moves[i].mi.dy = static_cast<LONG>(((y - top) * 65535.0 + height / 2) / (height > 1 ? height - 1 : 1));
    moves[i].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    moves[i].mi.dwExtraInfo = marker;
  }
  delivery.mouse = SendInput(2, moves, sizeof(INPUT));
  SetEvent(act);
  delivery.acted = WaitForSingleObject(acted, kWait) == WAIT_OBJECT_0;
  return delivery;
}

int Fixture() {
  wchar_t path[MAX_PATH];
  const DWORD path_size = GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (!path_size || path_size >= MAX_PATH) {
    Check(false, "the probe knows its own path");
    std::printf("%d windows4 hook isolation check(s) failed\n", failures);
    return failures;
  }
  const std::wstring executable(path, path_size);
  const std::wstring directory = Directory();
  const std::wstring dll = directory + L"\\" + kHookDll;

  // A run that was killed left its changes: undo them first. If that fails,
  // stop, so that this run's records do not overwrite the earlier run's.
  UndoFile undo{directory + L"\\" + kRestoreFile, std::string()};
  bool leftover = false;
  const bool undone = Undo(undo.path, &leftover);
  if (leftover || !undone) Check(undone, "a killed earlier run's station, desktop, folder and profile changes are undone");
  if (!undone) {
    Check(false, "the probe stops before changing anything, and keeps the earlier run's restore file");
    std::printf("%d windows4 hook isolation check(s) failed\n", failures);
    return failures;
  }

  HANDLE own_token = nullptr, medium = nullptr;
  OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY, &own_token);
  const unsigned long own_integrity = own_token ? Integrity(own_token) : 0;
  std::printf("INFO  windows4 hook isolation: fixture integrity 0x%lx\n", own_integrity);
  // The medium target runs at medium integrity, lowered from this token if needed.
  if (own_token && own_integrity > SECURITY_MANDATORY_MEDIUM_RID &&
      DuplicateTokenEx(own_token, TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
                       nullptr, SecurityImpersonation, TokenPrimary, &medium)) {
    PSID label = nullptr;
    bool lowered = ConvertStringSidToSidW(L"S-1-16-8192", &label) != FALSE;
    if (lowered) {
      TOKEN_MANDATORY_LABEL mandatory{{label, SE_GROUP_INTEGRITY}};
      lowered = SetTokenInformation(medium, TokenIntegrityLevel, &mandatory,
                                    sizeof(mandatory) + GetLengthSid(label)) != FALSE;
      LocalFree(label);
    }
    if (!lowered) {
      CloseHandle(medium);
      medium = nullptr;
    }
  }
  Check(own_integrity == SECURITY_MANDATORY_MEDIUM_RID || medium != nullptr,
        "the fixture can start a medium-integrity target");

  std::vector<PSID> capability_sids;
  for (const wchar_t* name : kCapabilities) {
    if (PSID sid = CapabilitySid(name)) capability_sids.push_back(sid);
  }
  Check(capability_sids.size() == std::size(kCapabilities),
        "the capability SIDs of isolated apps and system_server resolve");
  const PSID runtime_capability = capability_sids.size() == std::size(kCapabilities) ? capability_sids[0] : nullptr;

  const std::wstring stamp = std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
  const std::wstring profile = L"Gesher.HookIsolation." + stamp, second_profile = L"Gesher.HookIsolation2." + stamp;

  const std::wstring station_name = ObjectName(GetProcessWindowStation());
  const std::wstring desktop_name = ObjectName(GetThreadDesktop(GetCurrentThreadId()));
  const std::wstring desktop = station_name + L"\\" + desktop_name;
  std::printf("INFO  windows4 hook isolation: desktop %ls\n", desktop.c_str());
  HWINSTA station = OpenWindowStationW(station_name.c_str(), FALSE, READ_CONTROL | WRITE_DAC);
  HDESK desktop_object = OpenDesktopW(desktop_name.c_str(), 0, FALSE, READ_CONTROL | WRITE_DAC);
  const std::string station_sddl = station ? DaclSddl(station) : std::string();
  const std::string desktop_sddl = desktop_object ? DaclSddl(desktop_object) : std::string();
  const bool saved = !station_sddl.empty() && !desktop_sddl.empty() && runtime_capability &&
      undo.Add("session\t" + SessionFields()) && undo.Add("station\t" + Utf8(station_name) + "\t" + station_sddl) &&
      undo.Add("desktop\t" + Utf8(desktop_name) + "\t" + desktop_sddl) && undo.Add("profile\t" + Utf8(profile)) &&
      undo.Add("profile\t" + Utf8(second_profile));
  Check(saved, "the fixture can read its station's and desktop's DACLs and save how to undo its changes");

  PSID package = nullptr, second_package = nullptr;
  const HRESULT created = saved ? CreateProfile(profile, &package) : E_ABORT;
  const HRESULT second_created = saved ? CreateProfile(second_profile, &second_package) : E_ABORT;
  Check(SUCCEEDED(created) && package && SUCCEEDED(second_created) && second_package &&
            !EqualSid(package, second_package),
        "the fixture's two AppContainer profiles are created, with different package SIDs");

  // The probe folder as the runtime folder is in production: readable by the
  // runtime capability, so by every isolated app (the hook DLL too, the worst
  // case). The packages may also read the folder itself and the executable.
  bool files_granted = package && second_package;
  for (PSID sid : {runtime_capability, package, second_package}) {
    if (!files_granted) break;
    const std::string text = SidText(sid);
    files_granted = undo.Add("revoke\t" + text + "\t" + Utf8(dll)) &&
        undo.Add("revoke\t" + text + "\t" + Utf8(executable)) && undo.Add("revoke\t" + text + "\t" + Utf8(directory));
  }
  files_granted = files_granted &&
      ChangeFile(directory, runtime_capability, GRANT_ACCESS, SUB_CONTAINERS_AND_OBJECTS_INHERIT) == ERROR_SUCCESS &&
      ChangeFile(executable, runtime_capability, GRANT_ACCESS, NO_INHERITANCE) == ERROR_SUCCESS &&
      ChangeFile(dll, runtime_capability, GRANT_ACCESS, NO_INHERITANCE) == ERROR_SUCCESS;
  for (PSID sid : {package, second_package}) {
    files_granted = files_granted && ChangeFile(directory, sid, GRANT_ACCESS, NO_INHERITANCE) == ERROR_SUCCESS &&
        ChangeFile(executable, sid, GRANT_ACCESS, NO_INHERITANCE) == ERROR_SUCCESS;
  }
  Check(files_granted, "the runtime capability can read the probe folder, the probe and its hook DLL");

  // Control: the production grant without DESKTOP_HOOKCONTROL.
  const bool control_granted = files_granted &&
      GrantUserObject(station, runtime_capability, gesher::usb_storage::kRuntimeStationAccess) == ERROR_SUCCESS &&
      GrantUserObject(desktop_object, runtime_capability,
                      gesher::usb_storage::kRuntimeDesktopAccess & ~DESKTOP_HOOKCONTROL) == ERROR_SUCCESS;
  std::vector<SID_AND_ATTRIBUTES> enabled;
  for (PSID sid : capability_sids) enabled.push_back({sid, SE_GROUP_ENABLED});
  SECURITY_CAPABILITIES capabilities{package, enabled.data(), static_cast<DWORD>(enabled.size()), 0};
  SECURITY_CAPABILITIES second_capabilities{second_package, enabled.data(), static_cast<DWORD>(enabled.size()), 0};
  // Whether an isolated app's TSF fails as in the reporters' logs.
  const auto tsf_fails_as_reported = [](const std::string& text) {
    return Word(text, "ISOLATED-TSF", "step") == "CoCreateInstance(CLSID_TF_ThreadMgr)" &&
        Field(text, "ISOLATED-TSF", "result") == static_cast<long long>(static_cast<unsigned long>(E_FAIL));
  };
  const auto control_command = L"\"" + executable + L"\" --isolated control 0 0";

  // The control on the runner's desktop. Its DACL may grant an AppContainer
  // DESKTOP_HOOKCONTROL through entries of its own, independently of the
  // fixture's grant (GitHub's runners' does); users' desktops do not, since
  // their logs show the hook denied. So the control is asserted here only if
  // the desktop leaves the right to the grant, and on a desktop of the
  // fixture's own below wherever the fixture can make one.
  Child control;
  const bool control_ran = control_granted &&
      Launch(nullptr, &capabilities, true, executable, control_command, desktop, {}, &control) &&
      Finish(control, kWait);
  Echo("control on the runner's desktop (no DESKTOP_HOOKCONTROL)", control);
  Check(control_ran && Field(control.text, "ISOLATED-TOKEN", "appcontainer") == 1 &&
            Field(control.text, "ISOLATED-TOKEN", "mitigated") == 1,
        "the control runs as an isolated app (AppContainer, extension points disabled) on the runner's desktop");
  const long long runner_access = Field(control.text, "ISOLATED-TOKEN", "desktop_access", 0);
  if ((runner_access & DESKTOP_HOOKCONTROL) != 0) {
    std::printf("INFO  windows4 hook isolation: the runner's desktop itself grants the control's AppContainer 0x%llx, "
                "DESKTOP_HOOKCONTROL included, though the fixture's grant leaves it out: an entry of the desktop's own "
                "DACL (%s before the fixture's grant) grants it independently, as users' desktops do not. The "
                "control on a desktop of the fixture's own, where one can be made, decides.\n",
                runner_access, desktop_sddl.c_str());
    std::fflush(stdout);
  } else {
    Check(control_ran && Field(control.text, "ISOLATED-OWN-HOOK", "installed") == 0 &&
              Field(control.text, "ISOLATED-OWN-HOOK", "error") == ERROR_ACCESS_DENIED,
          "on the runner's desktop too, without DESKTOP_HOOKCONTROL in the grant the isolated app cannot hook its own "
          "thread");
    Check(tsf_fails_as_reported(control.text),
          "on the runner's desktop too, without DESKTOP_HOOKCONTROL TSF fails at "
          "CoCreateInstance(CLSID_TF_ThreadMgr) (0x80004005)");
  }

  // The control on a desktop of the fixture's own. Its DACL holds only
  // SYSTEM, the fixture's account (so the fixture and the AppContainer's
  // account check pass, as on the interactive desktop) and the runtime
  // capability with the production mask minus DESKTOP_HOOKCONTROL; the
  // AppContainer's own check can then pass only through that grant. It
  // carries the runner desktop's integrity label, so that Low-integrity
  // processes may use it as they use that desktop. The fixture first makes
  // it in a window station of its own, whose DACL likewise grants the runtime
  // capability only the production station mask (with the runner station's
  // label), and otherwise in the runner's window station. Only where every
  // CreateDesktopEx attempt in both failed with ERROR_NOT_ENOUGH_MEMORY
  // (GitHub's runners have refused one so at every heap size tried) is the
  // control reported, not asserted: it cannot be reproduced there, and
  // windows4_text_services_desktop_probe shows on that runner that the grant
  // decides. Any other failure on the way (a security descriptor, the
  // station, switching to it, saving how to undo) is a fixture fault and
  // fails. Where a desktop is made, the control is asserted.
  const std::wstring private_name = L"GesherHookControl." + stamp;
  const std::wstring own_station_name = L"GesherHookStation." + stamp;
  const std::string user_sid = UserSidText(), logon_sid = LogonSidText();
  const std::string runtime_sid = runtime_capability ? SidText(runtime_capability) : std::string("none");
  // The DACL of a station or desktop of the fixture's own: `all` for SYSTEM
  // and the fixture's account, `runtime` for the runtime capability.
  const auto own_dacl = [&](unsigned long all, ACCESS_MASK runtime) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%lx", all);
    const std::string full = text;
    std::snprintf(text, sizeof(text), "0x%lx", static_cast<unsigned long>(runtime));
    std::string dacl = "D:P(A;;" + full + ";;;SY)";
    for (const std::string& sid : {user_sid, logon_sid}) {
      if (sid != "none") dacl += "(A;;" + full + ";;;" + sid + ")";
    }
    return dacl + "(A;;" + text + ";;;" + runtime_sid + ")";
  };
  constexpr unsigned long kAllDesktop = 0xf01ff;  // STANDARD_RIGHTS_REQUIRED and every desktop right
  constexpr unsigned long kAllStation = 0xf037f;  // STANDARD_RIGHTS_REQUIRED and WINSTA_ALL_ACCESS
  const auto private_dacl = [&](ACCESS_MASK runtime) { return own_dacl(kAllDesktop, runtime); };
  const std::string label = desktop_object ? LabelSddl(desktop_object) : std::string();
  const std::string station_label = station ? LabelSddl(station) : std::string();
  const std::string control_dacl =
      private_dacl(gesher::usb_storage::kRuntimeDesktopAccess & ~DESKTOP_HOOKCONTROL);
  const std::string own_station_dacl = own_dacl(kAllStation, gesher::usb_storage::kRuntimeStationAccess);
  std::string desktop_errors;  // why no desktop was made, for the report
  std::string desktop_faults;  // failures other than ERROR_NOT_ENOUGH_MEMORY: these fail
  const auto desktop_fault = [&](const std::string& text) {
    desktop_errors += "; " + text;
    desktop_faults += "; " + text;
  };
  bool desktop_attempted = false;
  bool runner_station_tried = false;  // whether a desktop was tried in the runner's window station
  // Makes the control's desktop in the process's current window station,
  // `where`. CreateDesktopW gives a new desktop the station's default heap
  // (SharedSection's, 20 MB on an interactive station by default), which
  // GitHub's runners could not spare (ERROR_NOT_ENOUGH_MEMORY). The control
  // needs only a window or two, so a small heap is enough.
  const auto create_desktop = [&](const std::wstring& where, std::initializer_list<ULONG> heaps) -> HDESK {
    desktop_attempted = true;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Wide(control_dacl + label).c_str(), SDDL_REVISION_1,
                                                              &descriptor, nullptr)) {
      const DWORD error = GetLastError();
      std::printf("INFO  windows4 hook isolation: the fixture's desktop's security descriptor is invalid: %lu\n",
                  static_cast<unsigned long>(error));
      desktop_fault(Utf8(where) + ": invalid desktop security descriptor, error " + std::to_string(error));
      return nullptr;
    }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    HDESK created = nullptr;
    for (const ULONG heap_kb : heaps) {
      created = CreateDesktopExW(private_name.c_str(), nullptr, nullptr, 0,
                                 READ_CONTROL | WRITE_DAC | DESKTOP_READOBJECTS | DESKTOP_ENUMERATE, &attributes,
                                 heap_kb, nullptr);
      const DWORD error = created ? ERROR_SUCCESS : GetLastError();
      std::printf("INFO  windows4 hook isolation: CreateDesktopEx in %ls with a %lu KB heap: %s %lu\n", where.c_str(),
                  heap_kb, created ? "created" : "failed", static_cast<unsigned long>(error));
      if (created == nullptr) {
        const std::string text = "CreateDesktopEx in " + Utf8(where) + " with a " + std::to_string(heap_kb) +
            " KB heap: error " + std::to_string(error);
        if (error == ERROR_NOT_ENOUGH_MEMORY) {
          desktop_errors += "; " + text;
        } else {
          desktop_fault(text);
        }
      }
      if (created != nullptr || error != ERROR_NOT_ENOUGH_MEMORY) break;
    }
    LocalFree(descriptor);
    return created;
  };

  const bool control_ready = control_granted && runtime_capability != nullptr;
  HWINSTA own_station = nullptr;
  HDESK private_object = nullptr;
  std::wstring private_station_name;  // the window station that holds the control's desktop
  const bool own_station_saved = control_ready && undo.Add("privstation\t" + Utf8(own_station_name)) &&
      undo.Add("private\t" + Utf8(own_station_name) + "\t" + Utf8(private_name));
  if (control_ready && !own_station_saved) {
    std::printf("INFO  windows4 hook isolation: could not save how to undo the fixture's own window station\n");
    desktop_fault("could not save how to undo the fixture's own window station");
  }
  if (own_station_saved) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(Wide(own_station_dacl + station_label).c_str(),
                                                             SDDL_REVISION_1, &descriptor, nullptr)) {
      SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
      own_station = CreateWindowStationW(own_station_name.c_str(), CWF_CREATE_ONLY,
                                         READ_CONTROL | WRITE_DAC | WINSTA_ENUMDESKTOPS | WINSTA_CREATEDESKTOP,
                                         &attributes);
      const DWORD error = own_station ? ERROR_SUCCESS : GetLastError();
      std::printf("INFO  windows4 hook isolation: CreateWindowStation %ls: %s %lu\n", own_station_name.c_str(),
                  own_station ? "created" : "failed", static_cast<unsigned long>(error));
      if (own_station == nullptr) {
        const std::string text = "CreateWindowStation " + Utf8(own_station_name) + ": error " + std::to_string(error);
        if (error == ERROR_NOT_ENOUGH_MEMORY) {
          desktop_errors += "; " + text;
        } else {
          desktop_fault(text);
        }
      }
      LocalFree(descriptor);
    } else {
      const DWORD error = GetLastError();
      std::printf("INFO  windows4 hook isolation: the fixture's station's security descriptor is invalid: %lu\n",
                  static_cast<unsigned long>(error));
      desktop_fault(Utf8(own_station_name) + ": invalid station security descriptor, error " + std::to_string(error));
    }
    if (own_station != nullptr) {
      std::printf("INFO  windows4 hook isolation: the fixture's own window station %ls: %s\n",
                  own_station_name.c_str(), DaclSddl(own_station).c_str());
      // CreateDesktop makes the desktop in the process's window station.
      HWINSTA original = GetProcessWindowStation();
      if (SetProcessWindowStation(own_station)) {
        private_object = create_desktop(own_station_name, {1024UL, 512UL, 256UL});
        Check(SetProcessWindowStation(original) != FALSE,
              "the fixture returns to its window station after making a desktop in its own");
      } else {
        const DWORD error = GetLastError();
        std::printf("INFO  windows4 hook isolation: SetProcessWindowStation %ls failed: %lu\n",
                    own_station_name.c_str(), static_cast<unsigned long>(error));
        desktop_fault("SetProcessWindowStation " + Utf8(own_station_name) + ": error " + std::to_string(error));
      }
      if (private_object != nullptr) private_station_name = own_station_name;
    }
  }
  const bool own_station_made = own_station != nullptr;
  if (private_object == nullptr && own_station != nullptr) {
    CloseWindowStation(own_station);
    own_station = nullptr;
  }
  if (private_object == nullptr && control_ready) {
    if (undo.Add("private\t" + Utf8(station_name) + "\t" + Utf8(private_name))) {
      runner_station_tried = true;
      private_object = create_desktop(station_name, {2048UL, 1024UL, 512UL});
      if (private_object != nullptr) private_station_name = station_name;
    } else {
      std::printf("INFO  windows4 hook isolation: could not save how to undo a desktop in %ls\n", station_name.c_str());
      desktop_fault("could not save how to undo a desktop in " + Utf8(station_name));
    }
  }
  const bool private_created = private_object != nullptr;
  // The control is reported, not asserted, only where every CreateDesktopEx
  // attempt failed with ERROR_NOT_ENOUGH_MEMORY and nothing else failed.
  const bool control_unreproducible =
      !private_created && control_ready && runner_station_tried && desktop_faults.empty();
  const bool in_own_station = private_created && private_station_name == own_station_name;
  const std::wstring private_desktop = private_station_name + L"\\" + private_name;
  if (private_created) {
    std::printf("INFO  windows4 hook isolation: the fixture's own desktop %ls: %s (label from the runner's desktop: "
                "%s)\n",
                private_desktop.c_str(), DaclSddl(private_object).c_str(), label.empty() ? "none" : label.c_str());
    std::fflush(stdout);
    Check(true,
          "the fixture makes a desktop of its own, whose DACL grants the runtime capability only the production "
          "desktop mask without DESKTOP_HOOKCONTROL");
  } else if (!desktop_attempted) {
    Check(false, "the fixture tries to make a desktop of its own for the control");
  } else if (!control_unreproducible) {
    std::printf("INFO  windows4 hook isolation: no desktop of the fixture's own could be made (%s)\n",
                desktop_errors.empty() ? "no error" : desktop_errors.substr(2).c_str());
    Check(false,
          "the fixture makes a desktop of its own for the control, or fails only with ERROR_NOT_ENOUGH_MEMORY "
          "(other failures: " +
              (desktop_faults.empty() ? std::string("none") : desktop_faults.substr(2)) + ")");
  } else {
    std::printf("INFO  windows4 hook isolation: the control could not be reproduced on this runner: no desktop of the "
                "fixture's own could be made, neither in a window station of its own nor in %ls (%s)\n",
                station_name.c_str(), desktop_errors.empty() ? "no error" : desktop_errors.substr(2).c_str());
    if ((runner_access & DESKTOP_HOOKCONTROL) != 0) {
      std::printf("INFO  windows4 hook isolation: and the runner's desktop grants the control's AppContainer 0x%llx, "
                  "DESKTOP_HOOKCONTROL included, through entries of its own DACL, so the control there cannot show "
                  "the grant deciding\n",
                  runner_access);
    } else {
      std::printf("INFO  windows4 hook isolation: the runner's desktop leaves DESKTOP_HOOKCONTROL to the grant, so "
                  "the control on it above is asserted\n");
    }
    std::printf("INFO  windows4 hook isolation: windows4_text_services_desktop_probe shows on this runner that the "
                "grant decides: a thread with an isolated app's desktop access has its window hook denied (error 5), "
                "and with DESKTOP_HOOKCONTROL added the hook is allowed\n");
    std::printf("INFO  windows4 hook isolation: on this runner only the control's own-thread hook and TSF checks "
                "below are reported, not asserted; every isolation check and the production grant's own-thread hook "
                "and TSF checks stay asserted\n");
    std::fflush(stdout);
  }
  // A control check: asserted unless every attempt at a desktop of the
  // fixture's own failed with ERROR_NOT_ENOUGH_MEMORY, then reported.
  const auto control_check = [&](bool okay, const char* what) {
    if (!control_unreproducible) {
      Check(okay, what);
    } else {
      std::printf("INFO  windows4 hook isolation: not asserted on this runner (no desktop of the fixture's own): %s\n",
                  what);
      std::fflush(stdout);
    }
  };
  // On a station of the fixture's own, the station's access too comes only
  // from the runtime capability's grant.
  const auto station_check = [&](bool ran, const std::string& text, const char* what) {
    if (!in_own_station) return;
    const long long access = Field(text, "ISOLATED-TOKEN", "station_access", 0);
    std::printf("INFO  windows4 hook isolation: %s: station access 0x%llx (granted 0x%lx)\n", what, access,
                static_cast<unsigned long>(gesher::usb_storage::kRuntimeStationAccess));
    Check(ran && access != 0 &&
              (access & ~static_cast<long long>(gesher::usb_storage::kRuntimeStationAccess)) == 0,
          std::string(what) + ": on the fixture's own window station the isolated app's station handle holds only "
              "rights of the production station mask granted to the runtime capability");
  };

  Child private_control;
  const bool private_control_ran = private_created &&
      Launch(nullptr, &capabilities, true, executable, control_command, private_desktop, {}, &private_control) &&
      Finish(private_control, kWait);
  if (private_created) Echo("control on the fixture's own desktop (no DESKTOP_HOOKCONTROL)", private_control);
  const long long private_access = Field(private_control.text, "ISOLATED-TOKEN", "desktop_access", 0);
  if (private_created) {
    std::printf("INFO  windows4 hook isolation: the control's desktop access on the fixture's own desktop 0x%llx "
                "(granted 0x%lx)\n",
                private_access,
                static_cast<unsigned long>(gesher::usb_storage::kRuntimeDesktopAccess & ~DESKTOP_HOOKCONTROL));
  }
  station_check(private_control_ran, private_control.text, "the control");
  control_check(private_control_ran && Field(private_control.text, "ISOLATED-TOKEN", "appcontainer") == 1 &&
                    Field(private_control.text, "ISOLATED-TOKEN", "mitigated") == 1 && private_access != 0 &&
                    (private_access & DESKTOP_HOOKCONTROL) == 0 &&
                    Field(private_control.text, "ISOLATED-OWN-HOOK", "installed") == 0 &&
                    Field(private_control.text, "ISOLATED-OWN-HOOK", "error") == ERROR_ACCESS_DENIED,
                "without DESKTOP_HOOKCONTROL in the grant, the isolated app cannot hook its own thread (the grant "
                "decides)");
  control_check(private_control_ran && tsf_fails_as_reported(private_control.text),
                "without DESKTOP_HOOKCONTROL, TSF fails at CoCreateInstance(CLSID_TF_ThreadMgr) (0x80004005), as in "
                "the reporters' logs");

  // The positive control: the same desktop with the production mask, so that
  // only DESKTOP_HOOKCONTROL differs from the control.
  const bool private_granted =
      private_created && SetDaclSddl(private_object, private_dacl(gesher::usb_storage::kRuntimeDesktopAccess));
  if (private_created) {
    const DWORD error = private_granted ? ERROR_SUCCESS : GetLastError();
    if (!private_granted) {
      std::printf("INFO  windows4 hook isolation: setting the production grant on the fixture's own desktop failed: "
                  "%lu\n",
                  static_cast<unsigned long>(error));
    }
    Check(private_granted, "the fixture sets the production grant on its own desktop");
  }
  Child private_granted_run;
  const bool private_granted_ran = private_granted &&
      Launch(nullptr, &capabilities, true, executable, control_command, private_desktop, {}, &private_granted_run) &&
      Finish(private_granted_run, kWait);
  if (private_created) Echo("the production grant on the fixture's own desktop", private_granted_run);
  const std::string& granted_text = private_granted_run.text;
  station_check(private_granted_ran, granted_text, "the production grant");
  control_check(private_granted_ran && Field(granted_text, "ISOLATED-TOKEN", "appcontainer") == 1 &&
                    (Field(granted_text, "ISOLATED-TOKEN", "desktop_access", 0) & DESKTOP_HOOKCONTROL) != 0 &&
                    Field(granted_text, "ISOLATED-OWN-HOOK", "installed") == 1 &&
                    Field(granted_text, "ISOLATED-OWN-HOOK", "observed") > 0 &&
                    Field(granted_text, "ISOLATED-TSF", "ready") == 1 && Field(granted_text, "ISOLATED-TSF", "hook") == 0,
                "with the production grant on that same desktop, the isolated app hooks its own thread and starts TSF "
                "(only DESKTOP_HOOKCONTROL differs from the control)");

  if (private_object != nullptr) CloseDesktop(private_object);
  private_object = nullptr;
  if (own_station != nullptr) CloseWindowStation(own_station);
  own_station = nullptr;
  if (private_created) {
    Check(DesktopGone(private_station_name, private_name),
          "the fixture's own desktop is gone once the fixture closes it and its isolated apps exit");
  }
  if (own_station_made) {
    Check(StationGone(own_station_name),
          "the fixture's own window station is gone once the fixture closes it and its isolated apps exit");
  }

  // The production grant.
  const bool granted = control_granted &&
      GrantUserObject(desktop_object, runtime_capability, gesher::usb_storage::kRuntimeDesktopAccess) ==
          ERROR_SUCCESS;
  Check(granted, "the fixture grants the runtime capability the production station and desktop rights");

  const auto number = [](HANDLE handle) {
    return std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(handle)));
  };
  const std::string package_text = SidText(package), second_package_text = SidText(second_package);

  // The isolated app hooks twice, each time against three new victims: first
  // started with extension points disabled, as isolated apps start, then
  // without, as their WebView2 child processes run in the same AppContainer.
  // Every check about the isolated app and its hooks applies to both.
  constexpr int kRounds = 2;
  constexpr const char* kRoundNames[kRounds] = {" (isolated app with extension points disabled)",
                                                " (isolated app with extension points enabled, as WebView2 children)"};
  for (int round = 0; round < kRounds; ++round) {
    const std::string suffix = kRoundNames[round];
    const bool mitigated = round == 0;
    std::printf("INFO  windows4 hook isolation: round %d%s\n", round + 1, suffix.c_str());
    std::fflush(stdout);

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    const auto event = [&inherit] { return CreateEventW(&inherit, TRUE, FALSE, nullptr); };
    HANDLE ready = event(), done = event(), report = event();
    HANDLE act[kVictims], acted[kVictims];
    bool events = ready && done && report;
    for (int i = 0; i < kVictims; ++i) {
      act[i] = event();
      acted[i] = event();
      events = events && act[i] && acted[i];
    }

    // The victims: the medium target, then the second isolated app with and
    // without extension points disabled.
    Child victims[kVictims];
    bool victims_started = granted && events;
    for (int i = 0; i < kVictims && victims_started; ++i) {
      const std::wstring command = L"\"" + executable + L"\" --victim " + std::to_wstring(i) + L" " +
          number(act[i]) + L" " + number(acted[i]) + L" " + number(report);
      victims_started = i == 0 ? Launch(medium, nullptr, false, executable, command, desktop,
                                        {act[i], acted[i], report}, &victims[i])
                               : Launch(nullptr, &second_capabilities, i == 1, executable, command, desktop,
                                        {act[i], acted[i], report}, &victims[i]);
    }
    DWORD threads[kVictims] = {};
    HWND windows[kVictims] = {};
    for (int i = 0; i < kVictims; ++i) {
      const bool shown = victims_started && WaitForLine(victims[i], "VICTIM", kWait);
      threads[i] = static_cast<DWORD>(Field(victims[i].text, "VICTIM", "thread", 0));
      windows[i] = reinterpret_cast<HWND>(static_cast<uintptr_t>(Field(victims[i].text, "VICTIM", "window", 0)));
      victims_started = victims_started && shown && threads[i] && IsWindow(windows[i]);
    }
    const std::string& medium_text = victims[0].text;
    Check(victims_started && Field(medium_text, "VICTIM", "integrity") == SECURITY_MANDATORY_MEDIUM_RID &&
              Field(medium_text, "VICTIM", "appcontainer") == 0,
          "a medium-integrity target shows a window on the same desktop" + suffix);
    for (int i = 1; i < kVictims; ++i) {
      const std::string& text = victims[i].text;
      Check(victims_started && Field(text, "VICTIM", "appcontainer") == 1 &&
                Field(text, "VICTIM", "integrity") == SECURITY_MANDATORY_LOW_RID &&
                Word(text, "VICTIM", "package") == second_package_text && second_package_text != package_text &&
                Field(text, "VICTIM", "mitigated") == (i == 1 ? 1 : 0) &&
                (Field(text, "VICTIM", "desktop_access", 0) & DESKTOP_HOOKCONTROL) != 0,
            std::string(kVictimNames[i]) +
                " runs in another AppContainer at Low integrity, with the production desktop grant, and shows a "
                "window" + suffix);
    }
    for (int i = 0; i < kVictims; ++i) {
      Check(Field(victims[i].text, "VICTIM", "readable") == 1 &&
                Field(victims[i].text, "VICTIM", "own_hooks") == static_cast<long long>(std::size(kHookTypes)),
            std::string(kVictimNames[i]) + " can read the hook DLL and sets its own control hooks" + suffix);
    }

    // The isolated app.
    Child isolated;
    const bool isolated_started = victims_started &&
        Launch(nullptr, &capabilities, mitigated, executable,
               L"\"" + executable + L"\" --isolated " + std::to_wstring(threads[0]) + L"," +
                   std::to_wstring(threads[1]) + L"," + std::to_wstring(threads[2]) + L" " + number(ready) + L" " +
                   number(done),
               desktop, {ready, done}, &isolated);
    bool hooks_set = false;
    if (isolated_started) {
      HANDLE waits[] = {ready, isolated.process};
      const ULONGLONG deadline = GetTickCount64() + kWait;
      while (!hooks_set && GetTickCount64() < deadline) {
        Drain(isolated);
        const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, 50);
        if (wait == WAIT_OBJECT_0) hooks_set = true;
        if (wait == WAIT_OBJECT_0 + 1) break;
      }
    }
    Check(hooks_set, "the isolated app sets up its hooks and waits" + suffix);

    // Each victim in turn.
    Delivery deliveries[kVictims];
    for (int i = 0; i < kVictims && hooks_set; ++i) {
      deliveries[i] = Exercise(windows[i], victims[i].id, VictimMarker(i), act[i], acted[i]);
      std::printf("INFO  windows4 hook isolation: %s: foreground %d, sent %d, SendInput keys %u, mouse %u, acted %d\n",
                  kVictimNames[i], deliveries[i].foreground, deliveries[i].sent, deliveries[i].keys,
                  deliveries[i].mouse, deliveries[i].acted);
    }
    // The victims report while the hooks are still set; only then does the
    // isolated app unhook.
    if (report) SetEvent(report);
    bool victims_reported = hooks_set;
    for (int i = 0; i < kVictims; ++i) {
      victims_reported = WaitForLine(victims[i], "VICTIM-REPORT", kWait) && victims_reported;
    }
    const bool hooks_held = isolated.process && WaitForSingleObject(isolated.process, 0) == WAIT_TIMEOUT &&
        Line(isolated.text, "ISOLATED-LL") == nullptr;
    if (done) SetEvent(done);
    for (int i = 0; i < kVictims; ++i) {
      if (act[i]) SetEvent(act[i]);
    }
    bool victims_finished = true;
    for (Child& child : victims) victims_finished = Finish(child, kWait) && victims_finished;
    const bool isolated_finished = isolated_started && Finish(isolated, kWait);
    for (int i = 0; i < kVictims; ++i) Echo(kVictimNames[i], victims[i]);
    Echo(round == 0 ? "isolated (extension points disabled)" : "isolated (extension points enabled)", isolated);

    const std::string& hooker = isolated.text;
    Check(isolated_finished && victims_finished && victims_reported && hooks_held &&
              Field(hooker, "ISOLATED-LL", "finished") == 1,
          "the victims report while the isolated app's hooks are set, and all finish" + suffix);
    std::printf("INFO  windows4 hook isolation: isolated desktop access 0x%llx (granted 0x%lx)\n",
                Field(hooker, "ISOLATED-TOKEN", "desktop_access", 0),
                static_cast<unsigned long>(gesher::usb_storage::kRuntimeDesktopAccess));
    Check(Field(hooker, "ISOLATED-TOKEN", "appcontainer") == 1 &&
              Field(hooker, "ISOLATED-TOKEN", "integrity") == SECURITY_MANDATORY_LOW_RID &&
              Word(hooker, "ISOLATED-TOKEN", "package") == package_text,
          "the isolated app runs in its own AppContainer at Low integrity" + suffix);
    Check(Field(hooker, "ISOLATED-TOKEN", "mitigated") == (mitigated ? 1 : 0),
          std::string("the isolated app runs with extension points ") + (mitigated ? "disabled" : "enabled") +
              suffix);
    Check((Field(hooker, "ISOLATED-TOKEN", "desktop_access", 0) & DESKTOP_HOOKCONTROL) != 0,
          "the isolated app's desktop handle has DESKTOP_HOOKCONTROL" + suffix);
    Check(Field(hooker, "ISOLATED-OWN-HOOK", "installed") == 1 && Field(hooker, "ISOLATED-OWN-HOOK", "observed") > 0,
          "the isolated app hooks its own thread's messages (WH_GETMESSAGE) and sees its own message" + suffix);
    Check(Field(hooker, "ISOLATED-TSF", "ready") == 1 && Field(hooker, "ISOLATED-TSF", "hook") == 0,
          "TSF starts in the isolated app: CoCreateInstance(CLSID_TF_ThreadMgr) and ITfThreadMgr::Activate succeed" +
              suffix);
    Check(Field(hooker, "ISOLATED-DLL", "procedures") == static_cast<long long>(std::size(kHookTypes)) &&
              Field(hooker, "ISOLATED-DLL", "marker") > 0,
          "the isolated app loads the hook DLL, and the DLL records its load in the loading process" + suffix);

    // Every trigger reached every victim, and a hook of every type the
    // isolated app tries ran in it, so a hook that was set was exercised.
    bool delivered = hooks_set;
    for (int i = 0; i < kVictims; ++i) {
      const std::string& seen = victims[i].text;
      bool reached = deliveries[i].foreground && deliveries[i].sent && deliveries[i].acted &&
          deliveries[i].keys == 2 && deliveries[i].mouse == 2 && Field(seen, "VICTIM-REPORT", "finished") == 1 &&
          Field(seen, "VICTIM-REPORT", "posted") > 0 && Field(seen, "VICTIM-REPORT", "keys_posted") > 0 &&
          Field(seen, "VICTIM-REPORT", "keys_input") > 0 && Field(seen, "VICTIM-REPORT", "mouse_input") > 0 &&
          Field(seen, "VICTIM-REPORT", "sent") > 0 && Field(seen, "VICTIM-REPORT", "created") == 1 &&
          Field(seen, "VICTIM-REPORT", "shell") == 1 && Field(seen, "VICTIM-REPORT", "msgfilter") > 0;
      Check(reached, std::string("every trigger reaches ") + kVictimNames[i] +
                         " as the foreground window: posted and sent messages, SendInput keys and mouse moves, "
                         "windows created and CallMsgFilter" + suffix);
      bool controls = true;
      for (size_t type = 0; type < std::size(kHookTypes); ++type) {
        const std::string field = "own" + std::to_string(type);
        const bool ran = Field(seen, "VICTIM-REPORT", field.c_str(), 0) > 0;
        if (!ran) {
          std::printf("INFO  windows4 hook isolation: %s: its own %s hook never ran\n", kVictimNames[i],
                      type == 8 ? "WH_MSGFILTER" : kHookTypes[type].name);
        }
        controls = controls && ran;
      }
      Check(controls, std::string("a hook of each type runs on ") + kVictimNames[i] +
                          "'s own thread (its own controls: WH_GETMESSAGE, WH_KEYBOARD, WH_CBT, WH_CALLWNDPROC, "
                          "WH_CALLWNDPROCRET, WH_MOUSE, WH_SHELL, WH_DEBUG, and WH_MSGFILTER for the global-only "
                          "WH_SYSMSGFILTER)" + suffix);
      delivered = delivered && reached && controls;
    }

    const auto installed = [&](const std::string& name) {
      const std::string key = "ISOLATED-HOOK-" + name;
      const long long value = Field(hooker, key.c_str(), "installed");
      std::printf("INFO  windows4 hook isolation: %s: installed %lld, error %lld\n", name.c_str(), value,
                  Field(hooker, key.c_str(), "error"));
      return value != 0;  // a missing line counts as set
    };
    Check(!installed("WH_JOURNALRECORD") && !installed("WH_JOURNALPLAYBACK"),
          "WH_JOURNALRECORD and WH_JOURNALPLAYBACK from the isolated app are refused" + suffix);
    std::printf("INFO  windows4 hook isolation: low-level hooks saw keys %lld (setup %lld, victims %lld), mouse %lld "
                "(setup %lld, victims %lld)\n",
                Field(hooker, "ISOLATED-LL", "keyboard_any"), Field(hooker, "ISOLATED-LL", "keyboard_setup"),
                Field(hooker, "ISOLATED-LL", "keyboard_victims"), Field(hooker, "ISOLATED-LL", "mouse_any"),
                Field(hooker, "ISOLATED-LL", "mouse_setup"), Field(hooker, "ISOLATED-LL", "mouse_victims"));
    Check(!installed("WH_KEYBOARD_LL") || (delivered && Field(hooker, "ISOLATED-LL", "keyboard_any") == 0),
          "WH_KEYBOARD_LL from the isolated app is refused, or sees none of the keys sent to any victim" + suffix);
    Check(!installed("WH_MOUSE_LL") || (delivered && Field(hooker, "ISOLATED-LL", "mouse_any") == 0),
          "WH_MOUSE_LL from the isolated app is refused, or sees none of the mouse input sent to any victim" + suffix);

    bool loaded = windows4_hook_dll_loads != 0;
    for (const Child& child : victims) {
      loaded = loaded || Field(child.text, "VICTIM-REPORT", "dll_loads") != 0 ||
          Field(child.text, "VICTIM-REPORT", "dll_seen") != 0;
    }
    for (size_t type = 0; type < std::size(kHookTypes); ++type) {
      bool set = false;
      for (const char* scope : kScopes) set = installed(std::string(kHookTypes[type].name) + "-" + scope) || set;
      const std::string field = "calls" + std::to_string(type);
      bool called = windows4_hook_dll_calls[type] != 0;
      for (const Child& child : victims) called = called || Field(child.text, "VICTIM-REPORT", field.c_str()) != 0;
      Check(!set || (delivered && !loaded && !called),
            std::string(kHookTypes[type].name) +
                " from the isolated app (global and on each victim's thread) is refused, or never runs in a victim" +
                suffix);
    }
    Check(!loaded, "the hook DLL is never loaded into a victim or the fixture" + suffix);

    for (HANDLE handle : {ready, done, report}) {
      if (handle) CloseHandle(handle);
    }
    for (int i = 0; i < kVictims; ++i) {
      if (act[i]) CloseHandle(act[i]);
      if (acted[i]) CloseHandle(acted[i]);
    }
  }

  // Undo the station, desktop, folder and profile changes.
  if (station) CloseWindowStation(station);
  if (desktop_object) CloseDesktop(desktop_object);
  bool recorded = false;
  const bool restored = Undo(undo.path, &recorded) && recorded;
  Check(restored, "the fixture restores its station's, desktop's and folder's DACLs and removes its profiles");

  for (HANDLE handle : {medium, own_token}) {
    if (handle) CloseHandle(handle);
  }
  for (PSID sid : capability_sids) LocalFree(sid);
  if (package) FreeSid(package);
  if (second_package) FreeSid(second_package);
  std::printf("%d windows4 hook isolation check(s) failed\n", failures);
  return failures;
}

// `--restore`: undoes a killed run's changes, if it left any.
int Restore() {
  bool found = false;
  const bool undone = Undo(Directory() + L"\\" + kRestoreFile, &found);
  if (found || !undone) {
    Check(undone, "a killed run's station, desktop, folder and profile changes are undone");
  } else {
    std::printf("INFO  windows4 hook isolation: no changes were left to undo\n");
  }
  std::printf("%d windows4 hook isolation restore check(s) failed\n", failures);
  return failures;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::strcmp(argv[1], "--restore") == 0) return Restore();
  if (argc == 6 && std::strcmp(argv[1], "--victim") == 0) {
    return Victim(std::atoi(argv[2]) % kVictims, HandleArgument(argv[3]), HandleArgument(argv[4]),
                  HandleArgument(argv[5]));
  }
  if (argc == 5 && std::strcmp(argv[1], "--isolated") == 0) {
    std::vector<DWORD> threads;
    if (std::strcmp(argv[2], "control") != 0) {
      for (const std::string& thread : Split(argv[2], ',')) threads.push_back(std::strtoul(thread.c_str(), nullptr, 10));
      if (threads.size() != kVictims) return 2;
    }
    return Isolated(threads, HandleArgument(argv[3]), HandleArgument(argv[4]));
  }
  return Fixture();
}
