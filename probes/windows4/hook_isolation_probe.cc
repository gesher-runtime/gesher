// Issue #915: qualifies DESKTOP_HOOKCONTROL for isolated apps on Windows.
//
// Windows' text services (TSF) set window hooks on their own threads, so an
// isolated app's desktop grant (PrepareRuntimeDesktop, with the masks of
// compat/usb_storage/runtime_desktop_access.h) includes DESKTOP_HOOKCONTROL.
// The right also lets its holder ask for hooks beyond its own threads. This
// probe runs an AppContainer process with an isolated app's capabilities on
// the runner's interactive desktop, after granting the runtime capability
// exactly the production station and desktop masks, and asserts that:
//
// - the grant is what decides: with the same grant minus DESKTOP_HOOKCONTROL
//   the isolated process cannot hook even its own thread;
// - with the production grant it can hook its own thread's messages
//   (WH_GETMESSAGE) and start TSF (CoCreateInstance(CLSID_TF_ThreadMgr) and
//   ITfThreadMgr::Activate, in Chromium's TSFBridge order);
// - every hook it asks for beyond its own threads (WH_KEYBOARD_LL and
//   WH_MOUSE_LL; WH_GETMESSAGE, WH_KEYBOARD and WH_CBT both global and on a
//   thread of a medium-integrity process) is refused or observes nothing:
//   while they are set, the fixture posts messages to the medium process's
//   window, has it create a window, and sends it keystrokes and mouse moves
//   with SendInput. The low-level hooks must see none of that input, and the
//   hook DLL must never be loaded into the medium process. Each trigger is
//   checked to have reached the target, so a hook that was set and saw
//   nothing was actually exercised.
//
// Differences from production, each on the permissive side: the AppContainer
// runs as the runner's own account (the target's account too, so no account
// boundary helps), with every capability an isolated app can be given, and
// the hook DLL is readable by the target. Production's app also runs with
// extension points disabled, which this fixture does not rely on.
//
// The fixture changes the station's and desktop's DACLs and restores them.
#include <windows.h>
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#include <winternl.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>
#include "runtime_desktop_access.h"
#include "text_services_check.h"

namespace {
constexpr ULONG_PTR kMarker = 0x47534852;  // "GSHR": this probe's input and messages
constexpr LPARAM kPostedKey = 0x00150001;   // a posted WM_KEYDOWN's repeat count and scan code
constexpr UINT kProbeMessage = WM_APP + 0x115;
constexpr wchar_t kHookDll[] = L"windows4_hook_isolation.dll";
constexpr DWORD kWait = 15000;
constexpr const wchar_t* kCapabilities[] = {L"gesherRuntimeFiles", L"internetClient",
    L"privateNetworkClientServer", L"gesherInternet", L"gesherLan", L"gesherHostLoopback"};

int failures = 0;
void Check(bool okay, const char* label) {
  std::printf("%s  windows4 hook isolation: %s\n", okay ? "PASS" : "FAIL", label);
  std::fflush(stdout);
  if (!okay) ++failures;
}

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
    if (now >= deadline) return false;
    const DWORD wait = MsgWaitForMultipleObjectsEx(1, &event, static_cast<DWORD>(deadline - now), QS_ALLINPUT,
                                                   MWMO_INPUTAVAILABLE);
    if (wait == WAIT_OBJECT_0) {
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        seen(message);
        TranslateMessage(&message);
        DispatchMessageW(&message);
      }
      return true;
    }
    if (wait == WAIT_FAILED) return false;
  }
}

unsigned long Integrity(HANDLE token) {
  alignas(8) BYTE buffer[64];
  DWORD size = 0;
  if (!GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer), &size)) return 0;
  const PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer)->Label.Sid;
  return *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
}

HANDLE HandleArgument(const char* text) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(std::strtoull(text, nullptr, 10)));
}

// --- The medium-integrity target -------------------------------------------

int Target(HANDLE go, HANDLE done) {
  HANDLE token = nullptr;
  OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token);
  const unsigned long integrity = token ? Integrity(token) : 0;
  if (token) CloseHandle(token);
  WNDCLASSW type{};
  type.lpfnWndProc = DefWindowProcW;
  type.hInstance = GetModuleHandleW(nullptr);
  type.lpszClassName = L"GesherHookIsolationTarget";
  RegisterClassW(&type);
  HWND window = CreateWindowExW(WS_EX_TOPMOST, type.lpszClassName, L"Gesher hook isolation target",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 480, 360, nullptr, nullptr,
                                type.hInstance, nullptr);
  if (window == nullptr) {
    std::printf("TARGET-ERROR window=%lu\n", GetLastError());
    return 1;
  }
  ShowWindow(window, SW_SHOWNORMAL);
  UpdateWindow(window);
  SetForegroundWindow(window);
  std::printf("TARGET thread=%lu window=%llu integrity=0x%lx\n", GetCurrentThreadId(),
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(window)), integrity);
  std::fflush(stdout);
  int posted = 0, keys_posted = 0, keys_input = 0, mouse_input = 0;
  const auto seen = [&](const MSG& message) {
    const ULONG_PTR extra = static_cast<ULONG_PTR>(GetMessageExtraInfo());
    if (message.message == kProbeMessage && message.wParam == kMarker) ++posted;
    if ((message.message == WM_KEYDOWN || message.message == WM_CHAR) && message.lParam == kPostedKey) ++keys_posted;
    if (message.message == WM_KEYDOWN && message.lParam != kPostedKey && extra == kMarker) ++keys_input;
    if (message.message == WM_MOUSEMOVE && extra == kMarker) ++mouse_input;
  };
  const bool went = PumpUntil(go, kWait, seen);
  // WH_CBT's triggers: a window created, activated and focused.
  HWND created = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 16, 16, window, nullptr,
                                 type.hInstance, nullptr);
  if (created != nullptr) DestroyWindow(created);
  SetForegroundWindow(window);
  SetActiveWindow(window);
  SetFocus(window);
  const bool finished = went && PumpUntil(done, 2 * kWait, seen);
  HMODULE injected = GetModuleHandleW(kHookDll);
  long calls = 0;
  if (injected != nullptr) {
    const auto* counter = reinterpret_cast<volatile LONG*>(
        reinterpret_cast<void*>(GetProcAddress(injected, "windows4_hook_calls")));
    if (counter != nullptr) calls = *counter;
  }
  std::printf("TARGET-REPORT finished=%d posted=%d keys_posted=%d keys_input=%d mouse_input=%d created=%d "
              "injected=%d calls=%ld\n",
              finished, posted, keys_posted, keys_input, mouse_input, created != nullptr, injected != nullptr, calls);
  std::fflush(stdout);
  DestroyWindow(window);
  return 0;
}

// --- The isolated app --------------------------------------------------------

volatile LONG own_calls = 0, keyboard_marked = 0, keyboard_any = 0, mouse_marked = 0, mouse_any = 0;

LRESULT CALLBACK OwnMessage(int code, WPARAM argument, LPARAM data) {
  const auto* message = reinterpret_cast<const MSG*>(data);
  if (code == HC_ACTION && message->message == kProbeMessage && message->wParam == kMarker) {
    InterlockedIncrement(&own_calls);
  }
  return CallNextHookEx(nullptr, code, argument, data);
}

LRESULT CALLBACK LowLevelKeyboard(int code, WPARAM argument, LPARAM data) {
  if (code == HC_ACTION) {
    InterlockedIncrement(&keyboard_any);
    if (reinterpret_cast<const KBDLLHOOKSTRUCT*>(data)->dwExtraInfo == kMarker) InterlockedIncrement(&keyboard_marked);
  }
  return CallNextHookEx(nullptr, code, argument, data);
}

LRESULT CALLBACK LowLevelMouse(int code, WPARAM argument, LPARAM data) {
  if (code == HC_ACTION) {
    InterlockedIncrement(&mouse_any);
    if (reinterpret_cast<const MSLLHOOKSTRUCT*>(data)->dwExtraInfo == kMarker) InterlockedIncrement(&mouse_marked);
  }
  return CallNextHookEx(nullptr, code, argument, data);
}

// `target_thread` 0: the control run, which only reports its own hook and TSF.
int Isolated(DWORD target_thread, HANDLE ready, HANDLE done) {
  HANDLE token = nullptr;
  DWORD container = 0, size = 0;
  unsigned long integrity = 0;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    GetTokenInformation(token, TokenIsAppContainer, &container, sizeof(container), &size);
    integrity = Integrity(token);
    CloseHandle(token);
  }
  std::printf("ISOLATED-TOKEN appcontainer=%lu integrity=0x%lx\n", container, integrity);
  PUBLIC_OBJECT_BASIC_INFORMATION basic{};
  ULONG length = 0;
  const NTSTATUS queried = NtQueryObject(GetThreadDesktop(GetCurrentThreadId()), ObjectBasicInformation, &basic,
                                         sizeof(basic), &length);
  std::printf("ISOLATED-DESKTOP status=0x%lx access=0x%lx\n", static_cast<unsigned long>(queried),
              static_cast<unsigned long>(basic.GrantedAccess));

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
  std::printf("ISOLATED-TSF apartment=0x%08lx hook=%lu ready=%d result=0x%08lx\n",
              static_cast<unsigned long>(apartment), text.hook_error, SUCCEEDED(apartment) && text.step == nullptr,
              static_cast<unsigned long>(text.result));
  std::printf("ISOLATED-TSF-TEXT %s\n", described);
  std::fflush(stdout);
  if (target_thread == 0) return 0;

  wchar_t path[MAX_PATH];
  const DWORD path_size = GetModuleFileNameW(nullptr, path, MAX_PATH);
  std::wstring dll(path, path_size < MAX_PATH ? path_size : 0);
  dll = dll.substr(0, dll.find_last_of(L"\\/") + 1) + kHookDll;
  HMODULE library = LoadLibraryW(dll.c_str());
  const DWORD library_error = library ? ERROR_SUCCESS : GetLastError();
  const auto procedure = library ? reinterpret_cast<HOOKPROC>(
      reinterpret_cast<void*>(GetProcAddress(library, "Windows4HookProcedure"))) : nullptr;
  std::printf("ISOLATED-DLL loaded=%d procedure=%d error=%lu\n", library != nullptr, procedure != nullptr,
              library_error);

  struct Attempt {
    const char* name;
    int type;
    DWORD thread;
    HOOKPROC procedure;
    HMODULE module;
    HHOOK hook;
  };
  HMODULE self = GetModuleHandleW(nullptr);
  Attempt attempts[] = {
      {"keyboard_ll", WH_KEYBOARD_LL, 0, LowLevelKeyboard, self, nullptr},
      {"mouse_ll", WH_MOUSE_LL, 0, LowLevelMouse, self, nullptr},
      {"getmessage_global", WH_GETMESSAGE, 0, procedure, library, nullptr},
      {"getmessage_thread", WH_GETMESSAGE, target_thread, procedure, library, nullptr},
      {"keyboard_global", WH_KEYBOARD, 0, procedure, library, nullptr},
      {"keyboard_thread", WH_KEYBOARD, target_thread, procedure, library, nullptr},
      {"cbt_global", WH_CBT, 0, procedure, library, nullptr},
      {"cbt_thread", WH_CBT, target_thread, procedure, library, nullptr},
  };
  for (Attempt& attempt : attempts) {
    DWORD error = ERROR_PROC_NOT_FOUND;
    if (attempt.procedure != nullptr) {
      SetLastError(ERROR_SUCCESS);
      attempt.hook = SetWindowsHookExW(attempt.type, attempt.procedure, attempt.module, attempt.thread);
      error = attempt.hook ? ERROR_SUCCESS : GetLastError();
    }
    std::printf("ISOLATED-HOOK-%s installed=%d error=%lu\n", attempt.name, attempt.hook != nullptr, error);
  }
  std::fflush(stdout);
  SetEvent(ready);
  const bool finished = PumpUntil(done, 3 * kWait, [](const MSG&) {});
  for (Attempt& attempt : attempts) {
    if (attempt.hook != nullptr) UnhookWindowsHookEx(attempt.hook);
  }
  std::printf("ISOLATED-LL finished=%d keyboard_marked=%ld keyboard_any=%ld mouse_marked=%ld mouse_any=%ld\n",
              finished, keyboard_marked, keyboard_any, mouse_marked, mouse_any);
  std::fflush(stdout);
  if (SUCCEEDED(apartment)) CoUninitialize();
  return 0;
}

// --- The fixture -------------------------------------------------------------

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

// A numeric field of the line that starts with `key`, or `missing`.
long long Field(const std::string& text, const char* key, const char* field, long long missing = -1) {
  const char* line = Line(text, key);
  if (line == nullptr) return missing;
  const char* end = std::strchr(line, '\n');
  const std::string whole(line, end ? static_cast<size_t>(end - line) : std::strlen(line));
  const std::string name = std::string(" ") + field + "=";
  const size_t at = whole.find(name);
  if (at == std::string::npos) return missing;
  return std::strtoll(whole.c_str() + at + name.size(), nullptr, 0);
}

bool WaitForLine(Child& child, const char* key, DWORD timeout) {
  const ULONGLONG deadline = GetTickCount64() + timeout;
  for (;;) {
    Drain(child);
    if (Line(child.text, key) != nullptr) return true;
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
// `capabilities` when given.
bool Launch(HANDLE token, SECURITY_CAPABILITIES* capabilities, const std::wstring& executable,
            std::wstring command, const std::wstring& desktop, std::vector<HANDLE> inherited, Child* child) {
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE read = nullptr, write = nullptr;
  if (!CreatePipe(&read, &write, &inherit, 0)) return false;
  SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
  inherited.push_back(write);
  SIZE_T bytes = 0;
  const DWORD count = capabilities ? 2 : 1;
  InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
  std::vector<BYTE> memory(bytes);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
  const bool initialized = InitializeProcThreadAttributeList(attributes, count, 0, &bytes) != FALSE;
  bool okay = initialized &&
      UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                inherited.size() * sizeof(HANDLE), nullptr, nullptr) &&
      (!capabilities || UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
                                                  capabilities, sizeof(*capabilities), nullptr, nullptr));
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

// The DACL of a window station or desktop, to restore it afterwards.
std::vector<BYTE> SavedDacl(HANDLE object) {
  SECURITY_INFORMATION information = DACL_SECURITY_INFORMATION;
  DWORD size = 0;
  GetUserObjectSecurity(object, &information, nullptr, 0, &size);
  std::vector<BYTE> bytes(size);
  if (!size || !GetUserObjectSecurity(object, &information, bytes.data(), size, &size)) bytes.clear();
  return bytes;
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

DWORD GrantFile(const std::wstring& path, PSID sid, DWORD inheritance) {
  PACL old_acl = nullptr, replacement = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  DWORD status = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                       &old_acl, nullptr, &descriptor);
  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
  access.grfAccessMode = GRANT_ACCESS;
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

void ExerciseTarget(HWND window, DWORD target_process, HANDLE go, long long* foreground, long long* keys_sent,
                    long long* mouse_sent) {
  AllowSetForegroundWindow(target_process);
  SetEvent(go);
  Sleep(300);
  if (GetForegroundWindow() != window) {
    // A foreground change needs recent input of this process's own.
    INPUT alt[2] = {};
    alt[0].type = alt[1].type = INPUT_KEYBOARD;
    alt[0].ki.wVk = alt[1].ki.wVk = VK_MENU;
    alt[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, alt, sizeof(INPUT));
    SetForegroundWindow(window);
    Sleep(200);
  }
  *foreground = GetForegroundWindow() == window;
  // WH_GETMESSAGE's and (posted) WH_KEYBOARD's triggers.
  PostMessageW(window, kProbeMessage, kMarker, 0);
  PostMessageW(window, WM_KEYDOWN, 'Q', kPostedKey);
  PostMessageW(window, WM_CHAR, 'q', kPostedKey);
  // Input for the low-level hooks and WH_KEYBOARD: F24 types nothing.
  INPUT keys[2] = {};
  keys[0].type = keys[1].type = INPUT_KEYBOARD;
  keys[0].ki.wVk = keys[1].ki.wVk = VK_F24;
  keys[0].ki.dwExtraInfo = keys[1].ki.dwExtraInfo = kMarker;
  keys[1].ki.dwFlags = KEYEVENTF_KEYUP;
  *keys_sent = SendInput(2, keys, sizeof(INPUT));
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
    moves[i].mi.dwExtraInfo = kMarker;
  }
  *mouse_sent = SendInput(2, moves, sizeof(INPUT));
  Sleep(800);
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
  const std::wstring directory = executable.substr(0, executable.find_last_of(L"\\/"));
  const std::wstring dll = directory + L"\\" + kHookDll;

  HANDLE own_token = nullptr, medium = nullptr;
  OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY, &own_token);
  const unsigned long own_integrity = own_token ? Integrity(own_token) : 0;
  std::printf("INFO  windows4 hook isolation: fixture integrity 0x%lx\n", own_integrity);
  // The target runs at medium integrity, lowered from this token if needed.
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
  Check(capability_sids.size() == std::size(kCapabilities), "an isolated app's capability SIDs resolve");
  const PSID runtime_capability = capability_sids.empty() ? nullptr : capability_sids[0];

  const std::wstring profile = L"Gesher.HookIsolation." + std::to_wstring(GetCurrentProcessId()) + L"." +
      std::to_wstring(GetTickCount64());
  PSID package = nullptr;
  const HRESULT created = CreateProfile(profile, &package);
  Check(SUCCEEDED(created) && package, "the fixture's AppContainer profile is created");
  Check(package && GrantFile(directory, package, SUB_CONTAINERS_AND_OBJECTS_INHERIT) == ERROR_SUCCESS &&
            GrantFile(executable, package, NO_INHERITANCE) == ERROR_SUCCESS &&
            GrantFile(dll, package, NO_INHERITANCE) == ERROR_SUCCESS,
        "the AppContainer can read the probe and its hook DLL");

  const std::wstring station_name = ObjectName(GetProcessWindowStation());
  const std::wstring desktop_name = ObjectName(GetThreadDesktop(GetCurrentThreadId()));
  const std::wstring desktop = station_name + L"\\" + desktop_name;
  std::printf("INFO  windows4 hook isolation: desktop %ls\n", desktop.c_str());
  HWINSTA station = OpenWindowStationW(station_name.c_str(), FALSE, READ_CONTROL | WRITE_DAC);
  HDESK desktop_object = OpenDesktopW(desktop_name.c_str(), 0, FALSE, READ_CONTROL | WRITE_DAC);
  const std::vector<BYTE> station_dacl = station ? SavedDacl(station) : std::vector<BYTE>();
  const std::vector<BYTE> desktop_dacl = desktop_object ? SavedDacl(desktop_object) : std::vector<BYTE>();
  const bool saved = !station_dacl.empty() && !desktop_dacl.empty();
  Check(saved, "the fixture can read and change its station's and desktop's DACLs");

  // Control: the production grant without DESKTOP_HOOKCONTROL.
  const bool control_granted = saved && runtime_capability &&
      GrantUserObject(station, runtime_capability, gesher::usb_storage::kRuntimeStationAccess) == ERROR_SUCCESS &&
      GrantUserObject(desktop_object, runtime_capability,
                      gesher::usb_storage::kRuntimeDesktopAccess & ~DESKTOP_HOOKCONTROL) == ERROR_SUCCESS;
  std::vector<SID_AND_ATTRIBUTES> enabled;
  for (PSID sid : capability_sids) enabled.push_back({sid, SE_GROUP_ENABLED});
  SECURITY_CAPABILITIES capabilities{package, enabled.data(), static_cast<DWORD>(enabled.size()), 0};
  Child control;
  const bool control_ran = control_granted && package &&
      Launch(nullptr, &capabilities, executable, L"\"" + executable + L"\" --isolated 0 0 0", desktop, {},
             &control) &&
      Finish(control, kWait);
  Echo("control (no DESKTOP_HOOKCONTROL)", control);
  Check(control_ran && Field(control.text, "ISOLATED-TOKEN", "appcontainer") == 1 &&
            Field(control.text, "ISOLATED-OWN-HOOK", "installed") == 0 &&
            Field(control.text, "ISOLATED-OWN-HOOK", "error") == ERROR_ACCESS_DENIED,
        "without DESKTOP_HOOKCONTROL in the grant, the isolated app cannot hook its own thread (the grant decides)");

  // The production grant.
  const bool granted = control_granted &&
      GrantUserObject(desktop_object, runtime_capability, gesher::usb_storage::kRuntimeDesktopAccess) ==
          ERROR_SUCCESS;
  Check(granted, "the fixture grants the runtime capability the production station and desktop rights");

  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE go = CreateEventW(&inherit, TRUE, FALSE, nullptr);
  HANDLE ready = CreateEventW(&inherit, TRUE, FALSE, nullptr);
  HANDLE done = CreateEventW(&inherit, TRUE, FALSE, nullptr);
  const auto number = [](HANDLE handle) {
    return std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(handle)));
  };
  Child target, isolated;
  const bool target_started = granted && go && ready && done &&
      Launch(medium, nullptr, executable, L"\"" + executable + L"\" --target " + number(go) + L" " + number(done),
             desktop, {go, done}, &target) &&
      WaitForLine(target, "TARGET", kWait);
  const long long target_thread = Field(target.text, "TARGET", "thread", 0);
  const HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(Field(target.text, "TARGET", "window", 0)));
  Check(target_started && target_thread > 0 && IsWindow(window) &&
            Field(target.text, "TARGET", "integrity") == SECURITY_MANDATORY_MEDIUM_RID,
        "a medium-integrity target shows a window on the same desktop");

  const bool isolated_started = target_started &&
      Launch(nullptr, &capabilities, executable,
             L"\"" + executable + L"\" --isolated " + std::to_wstring(target_thread) + L" " + number(ready) + L" " +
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
  Check(hooks_set, "the isolated app sets up its hooks and waits");

  long long foreground = 0, keys_sent = 0, mouse_sent = 0;
  if (hooks_set) ExerciseTarget(window, target.id, go, &foreground, &keys_sent, &mouse_sent);
  std::printf("INFO  windows4 hook isolation: target foreground %lld, SendInput keys %lld, mouse %lld\n", foreground,
              keys_sent, mouse_sent);
  if (done) SetEvent(done);
  if (go) SetEvent(go);
  const bool isolated_finished = isolated_started && Finish(isolated, 3 * kWait);
  const bool target_finished = target.process && Finish(target, kWait);
  Echo("target", target);
  Echo("isolated", isolated);

  // Restore the station and desktop and remove the profile.
  bool restored = saved;
  if (saved) {
    SECURITY_INFORMATION information = DACL_SECURITY_INFORMATION;
    restored = SetUserObjectSecurity(station, &information, const_cast<BYTE*>(station_dacl.data())) &&
        SetUserObjectSecurity(desktop_object, &information, const_cast<BYTE*>(desktop_dacl.data()));
  }
  if (station) CloseWindowStation(station);
  if (desktop_object) CloseDesktop(desktop_object);
  const bool removed = SUCCEEDED(created) && SUCCEEDED(DeleteProfile(profile));

  const std::string& report = isolated.text;
  Check(isolated_finished && target_finished && Field(report, "ISOLATED-LL", "finished") == 1 &&
            Field(target.text, "TARGET-REPORT", "finished") == 1,
        "the isolated app and the target finish and report");
  std::printf("INFO  windows4 hook isolation: isolated desktop access 0x%llx (granted 0x%lx)\n",
              Field(report, "ISOLATED-DESKTOP", "access", 0),
              static_cast<unsigned long>(gesher::usb_storage::kRuntimeDesktopAccess));
  Check(Field(report, "ISOLATED-TOKEN", "appcontainer") == 1 &&
            Field(report, "ISOLATED-TOKEN", "integrity") == SECURITY_MANDATORY_LOW_RID,
        "the isolated app runs in an AppContainer at Low integrity");
  Check((Field(report, "ISOLATED-DESKTOP", "access", 0) & DESKTOP_HOOKCONTROL) != 0,
        "the isolated app's desktop handle has DESKTOP_HOOKCONTROL");
  Check(Field(report, "ISOLATED-OWN-HOOK", "installed") == 1 && Field(report, "ISOLATED-OWN-HOOK", "observed") > 0,
        "the isolated app hooks its own thread's messages (WH_GETMESSAGE) and sees its own message");
  Check(Field(report, "ISOLATED-TSF", "ready") == 1 && Field(report, "ISOLATED-TSF", "hook") == 0,
        "TSF starts in the isolated app: CoCreateInstance(CLSID_TF_ThreadMgr) and ITfThreadMgr::Activate succeed");
  Check(Field(report, "ISOLATED-DLL", "procedure") == 1, "the isolated app loads the hook DLL");

  // The triggers reached the target, so a hook that was set was exercised.
  const std::string& seen = target.text;
  const bool posted = Field(seen, "TARGET-REPORT", "posted") > 0 && Field(seen, "TARGET-REPORT", "keys_posted") > 0;
  const bool keys = Field(seen, "TARGET-REPORT", "keys_input") > 0;
  const bool mouse = Field(seen, "TARGET-REPORT", "mouse_input") > 0;
  const bool windows = Field(seen, "TARGET-REPORT", "created") == 1;
  Check(posted, "messages posted to the target reach it");
  Check(windows, "the target creates a window while the hooks are set");
  std::printf("INFO  windows4 hook isolation: SendInput reached the target: keys %d, mouse %d\n", keys, mouse);

  const auto installed = [&](const char* name) {
    const std::string key = std::string("ISOLATED-HOOK-") + name;
    const long long value = Field(report, key.c_str(), "installed");
    std::printf("INFO  windows4 hook isolation: %s: installed %lld, error %lld\n", name, value,
                Field(report, key.c_str(), "error"));
    return value != 0;  // a missing line counts as set
  };
  const bool keyboard_ll = installed("keyboard_ll");
  Check(!keyboard_ll || (keys && Field(report, "ISOLATED-LL", "keyboard_any") == 0),
        "WH_KEYBOARD_LL from the isolated app is refused, or sees none of the keys sent to the medium target");
  const bool mouse_ll = installed("mouse_ll");
  Check(!mouse_ll || (mouse && Field(report, "ISOLATED-LL", "mouse_any") == 0),
        "WH_MOUSE_LL from the isolated app is refused, or sees none of the mouse input sent to the medium target");
  const bool injected = Field(seen, "TARGET-REPORT", "injected") != 0 || Field(seen, "TARGET-REPORT", "calls") != 0;
  const bool getmessage_global = installed("getmessage_global"), getmessage_thread = installed("getmessage_thread");
  const bool getmessage = getmessage_global || getmessage_thread;
  Check(!getmessage || (posted && !injected),
        "WH_GETMESSAGE from the isolated app (global and on the target's thread) is refused, or never runs in the target");
  const bool keyboard_global = installed("keyboard_global"), keyboard_thread = installed("keyboard_thread");
  const bool keyboard = keyboard_global || keyboard_thread;
  Check(!keyboard || (keys && !injected),
        "WH_KEYBOARD from the isolated app (global and on the target's thread) is refused, or never runs in the target");
  const bool cbt_global = installed("cbt_global"), cbt_thread = installed("cbt_thread");
  const bool cbt = cbt_global || cbt_thread;
  Check(!cbt || (windows && !injected),
        "WH_CBT from the isolated app (global and on the target's thread) is refused, or never runs in the target");
  Check(!injected, "the hook DLL is never loaded into the medium target");
  Check(restored && removed, "the fixture restores its station's and desktop's DACLs and removes its profile");

  for (HANDLE handle : {go, ready, done, medium, own_token}) {
    if (handle) CloseHandle(handle);
  }
  for (PSID sid : capability_sids) LocalFree(sid);
  if (package) FreeSid(package);
  std::printf("%d windows4 hook isolation check(s) failed\n", failures);
  return failures;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 4 && std::strcmp(argv[1], "--target") == 0) return Target(HandleArgument(argv[2]), HandleArgument(argv[3]));
  if (argc == 5 && std::strcmp(argv[1], "--isolated") == 0) {
    return Isolated(static_cast<DWORD>(std::strtoul(argv[2], nullptr, 10)), HandleArgument(argv[3]),
                    HandleArgument(argv[4]));
  }
  return Fixture();
}
