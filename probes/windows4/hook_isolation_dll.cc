// Issue #915: the hook procedures windows4_hook_isolation_probe's isolated app
// asks Windows to run in other processes (global hooks and hooks on other
// processes' threads). Windows serves such a hook by loading this DLL into each
// process whose thread it reaches. The DLL records that where the probe's
// victims can read it at any later time, even after Windows unloaded it again:
// in counters that the probe's executable exports (windows4_hook_dll_loads,
// and one windows4_hook_dll_calls entry per hook type). In any other process
// those exports are missing and the DLL records nothing.
#include <windows.h>

namespace {

volatile LONG* HostCounters(const char* name) {
  HMODULE host = GetModuleHandleW(nullptr);
  return host ? reinterpret_cast<volatile LONG*>(reinterpret_cast<void*>(GetProcAddress(host, name))) : nullptr;
}

template <int Type>
LRESULT Record(int code, WPARAM argument, LPARAM data) {
  if (volatile LONG* calls = HostCounters("windows4_hook_dll_calls")) InterlockedIncrement(&calls[Type]);
  return CallNextHookEx(nullptr, code, argument, data);
}

}  // namespace

// One procedure per hook type, in the order of the probe's kHookTypes.
#define WINDOWS4_HOOK_PROCEDURE(n)                                                                      \
  extern "C" __declspec(dllexport) LRESULT CALLBACK Windows4HookProcedure##n(int code, WPARAM argument, \
                                                                            LPARAM data) {              \
    return Record<n>(code, argument, data);                                                             \
  }
WINDOWS4_HOOK_PROCEDURE(0)
WINDOWS4_HOOK_PROCEDURE(1)
WINDOWS4_HOOK_PROCEDURE(2)
WINDOWS4_HOOK_PROCEDURE(3)
WINDOWS4_HOOK_PROCEDURE(4)
WINDOWS4_HOOK_PROCEDURE(5)
WINDOWS4_HOOK_PROCEDURE(6)
WINDOWS4_HOOK_PROCEDURE(7)
WINDOWS4_HOOK_PROCEDURE(8)
#undef WINDOWS4_HOOK_PROCEDURE

// Only GetModuleHandleW and GetProcAddress on the already loaded executable,
// which are safe under the loader lock.
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, void*) {
  if (reason == DLL_PROCESS_ATTACH) {
    if (volatile LONG* loads = HostCounters("windows4_hook_dll_loads")) InterlockedIncrement(loads);
  }
  return TRUE;
}
