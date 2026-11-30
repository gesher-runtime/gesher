// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// The process-shared futex contract (futex_process_contract_test.inc) on
// Gesher's Windows implementation: the production gesher_posix futex,
// robust-list, mmap and kill(2) code, with each participant a separate
// Windows process started from this executable. A directed signal is the
// futex interrupt request the bionic shim makes for one (futex_interrupt.h).
#include <gesher/clocks.h>
#include <gesher/futex_interrupt.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <windows.h>

namespace {

struct fp_child {
  HANDLE process;
  DWORD pid;
};

fp_child FP_SPAWN(const char* role, const char* path) {
  wchar_t exe[MAX_PATH];
  wchar_t command[2 * MAX_PATH + 64];
  fp_child child{nullptr, 0};
  if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return child;
  swprintf(command, sizeof(command) / sizeof(*command), L"\"%ls\" %hs \"%hs\"", exe, role, path);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION info{};
  if (!CreateProcessW(exe, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info)) {
    fprintf(stderr, "spawn %s failed: %lu\n", role, GetLastError());
    return child;
  }
  CloseHandle(info.hThread);
  child.process = info.hProcess;
  child.pid = info.dwProcessId;
  return child;
}

int FP_REAP(fp_child child) {
  if (child.process == nullptr) return -1;
  DWORD code = 255;
  if (WaitForSingleObject(child.process, 20000) != WAIT_OBJECT_0) {
    TerminateProcess(child.process, 254);
    WaitForSingleObject(child.process, INFINITE);
  }
  GetExitCodeProcess(child.process, &code);
  CloseHandle(child.process);
  return static_cast<int>(code);
}

void FP_KILL(fp_child child) { kill(static_cast<pid_t>(child.pid), SIGKILL); }

gesher_futex_interrupt g_cell = GESHER_FUTEX_INTERRUPT_INIT;

void FP_INTERRUPTIBLE() { gesher_futex_interrupt_attach(&g_cell); }
void FP_INTERRUPT(pthread_t) { gesher_futex_interrupt_request(&g_cell); }

}  // namespace

#define FP_CLOCK_GETTIME gesher::AndroidClockGettime
#include "futex_process_contract_test.inc"

int main(int argc, char** argv) {
  if (argc == 3) return fp_run_child(argv[1], argv[2]);
  if (argc != 1) return 2;
  char path[64];
  snprintf(path, sizeof(path), "futex-process-%lu.tmp", GetCurrentProcessId());
  return fp_parent(path);
}
