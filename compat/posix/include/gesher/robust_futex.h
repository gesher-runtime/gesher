// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Robust futex lists (set_robust_list(2)) at thread and process exit.
//
// Linux walks a thread's robust list when the thread exits, when its process
// exits (exit_group, a fatal signal, SIGKILL) and when it execs: every lock
// word the thread still owns becomes FUTEX_OWNER_DIED and a waiter is woken,
// so the next locker of a robust mutex learns that its owner died
// (EOWNERDEAD). Windows ends threads and processes without such a step, so
// Gesher's exit paths call these first. The registry belongs to the
// executable (compat/posix/src/robust_list.cc), whichever module calls.
//
// Another process ended with TerminateProcess by something other than
// Gesher's kill(2) runs none of this: its robust lists stay unprocessed. A
// PI lock it held still passes to a waiter (syscall.cc), as on Linux.
#pragma once

#include <windows.h>

namespace gesher {
namespace robust_detail {
template <typename Fn>
Fn Export(const char* name) {
  return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), name)));
}
}  // namespace robust_detail

// The calling thread is ending: walk its robust list.
inline void RobustListThreadExit() {
  using Fn = void (*)();
  static const Fn fn = robust_detail::Export<Fn>("gesher_robust_thread_exit_v1");
  if (fn != nullptr) fn();
}

// This process is ending (or execs): walk every thread's robust list.
inline void RobustListProcessExit() {
  using Fn = void (*)();
  static const Fn fn = robust_detail::Export<Fn>("gesher_robust_process_exit_v1");
  if (fn != nullptr) fn();
}

// Before Gesher's kill(2) terminates process `pid` (SIGKILL, or a signal
// whose default action ends a process that is not Gesher's own): if that
// process registered robust lists, it walks them first (bounded wait).
inline void RobustListBeforeKill(DWORD pid) {
  using Fn = void (*)(DWORD);
  static const Fn fn = robust_detail::Export<Fn>("gesher_robust_before_kill_v1");
  if (fn != nullptr) fn(pid);
}

}  // namespace gesher
