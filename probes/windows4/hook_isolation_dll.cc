// Issue #915: the hook procedure windows4_hook_isolation_probe's isolated app
// asks Windows to run in other processes (global hooks and hooks on another
// process's thread). Windows loads this DLL into each process whose thread a
// hook reaches, so the probe's medium-integrity target finds it among its own
// modules if a hook from the isolated app reached it, and reads how many
// calls it counted there.
#include <windows.h>

extern "C" {
__declspec(dllexport) volatile LONG windows4_hook_calls = 0;

__declspec(dllexport) LRESULT CALLBACK Windows4HookProcedure(int code, WPARAM argument, LPARAM data) {
  InterlockedIncrement(&windows4_hook_calls);
  return CallNextHookEx(nullptr, code, argument, data);
}
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, void*) { return TRUE; }
