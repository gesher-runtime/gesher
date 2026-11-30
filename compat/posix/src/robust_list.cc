// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// set_robust_list(2)/get_robust_list(2) and the walk of the robust lists when
// a thread or process ends (Linux kernel/futex/core.c, exit_robust_list).
//
// A thread registers the head of a list of the lock words it owns; userspace
// alone maintains the list. Linux walks it as the thread exits, and so does
// Gesher, from the exit paths (gesher/robust_futex.h): each word the thread
// still owns becomes FUTEX_OWNER_DIED and a waiter learns of it
// (syscall.cc, gesher::futex::HandleDeath). The registry belongs to the
// executable, whichever module makes the system call.
//
// A process Gesher's kill(2) ends walks its lists first: a process that
// registered one publishes the address of its walk routine in a named
// section, and the killer starts that routine in it as a remote thread and
// waits for it (bounded) before terminating the process.

#include "futex_internal.h"

#include <errno.h>
#include <gesher/fork.h>
#include <gesher/robust_futex.h>
#include <gesher/tid.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wchar.h>
#include <windows.h>
#include <tlhelp32.h>

static_assert(sizeof(robust_list_head) == 24, "Linux's LP64 struct robust_list_head");

extern "C" __declspec(dllexport) DWORD WINAPI gesher_robust_kill_routine_v1(void*);

namespace {

struct RobustThread {
  DWORD win_tid;
  int32_t tid;
  uintptr_t head;
};

SRWLOCK g_lock = SRWLOCK_INIT;
RobustThread* g_threads = nullptr;
size_t g_count = 0;
size_t g_capacity = 0;
HANDLE g_marker = nullptr;
DWORD g_marker_pid = 0;
volatile LONG g_atexit = 0;
volatile LONG g_process_walked = 0;

// The bounded wait for another process's own walk before it is terminated.
constexpr DWORD kRemoteWalkMs = 2000;

struct Marker {
  uint64_t created;  // the process's creation time: a reused PID is not it
  uint64_t routine;  // gesher_robust_kill_routine_v1 in that process
};

void MarkerName(DWORD pid, wchar_t (&out)[64]) {
  swprintf(out, 64, L"Local\\Gesher.Robust.v1.%lu", static_cast<unsigned long>(pid));
}

uint64_t CreationTime(HANDLE process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
  return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

// Inaccessible list memory ends the walk, as a faulting read ends Linux's.
bool ReadWord(uintptr_t address, uint64_t* value) {
  SIZE_T read = 0;
  return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), value,
                           sizeof(*value), &read) && read == sizeof(*value);
}

void Walk(uintptr_t head, int32_t tid) {
  if (head == 0 || tid <= 0) return;
  uint64_t first, offset, pending_raw;
  if (!ReadWord(head, &first) || !ReadWord(head + 8, &offset) || !ReadWord(head + 16, &pending_raw))
    return;
  const auto word = [offset](uintptr_t entry) {
    return reinterpret_cast<volatile int*>(entry + static_cast<uintptr_t>(offset));
  };
  // The low bit of each list pointer marks a PI futex.
  uintptr_t entry = static_cast<uintptr_t>(first & ~uint64_t{1});
  bool pi = (first & 1) != 0;
  const uintptr_t pending = static_cast<uintptr_t>(pending_raw & ~uint64_t{1});
  const bool pending_pi = (pending_raw & 1) != 0;
  for (unsigned limit = ROBUST_LIST_LIMIT; entry != head;) {
    // Read the next entry before the word changes hands.
    uint64_t next = 0;
    const bool more = ReadWord(entry, &next);
    // A pending operation can already be on the list: handle it once.
    if (entry != pending) gesher::futex::HandleDeath(word(entry), tid, pi, false);
    if (!more) return;
    entry = static_cast<uintptr_t>(next & ~uint64_t{1});
    pi = (next & 1) != 0;
    if (--limit == 0) break;  // a circular or excessive list
  }
  if (pending != 0) gesher::futex::HandleDeath(word(pending), tid, pending_pi, true);
}

void WalkAll() {
  AcquireSRWLockShared(&g_lock);
  for (size_t i = 0; i < g_count; ++i) Walk(g_threads[i].head, g_threads[i].tid);
  ReleaseSRWLockShared(&g_lock);
}

void ProcessExit() {
  if (InterlockedExchange(&g_process_walked, 1) != 0) return;
  WalkAll();
}

void AtExit() { ProcessExit(); }

void SuspendOtherThreads() {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return;
  const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
    if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self) continue;
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
    if (thread == nullptr) continue;
    SuspendThread(thread);
    CloseHandle(thread);
  }
  CloseHandle(snapshot);
}

// Caller holds g_lock exclusively.
bool PublishLocked() {
  const DWORD pid = GetCurrentProcessId();
  if (g_marker_pid == pid) return true;
  wchar_t name[64];
  MarkerName(pid, name);
  HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                     sizeof(Marker), name);
  if (section == nullptr) return false;
  auto* marker = static_cast<Marker*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(Marker)));
  if (marker == nullptr) {
    CloseHandle(section);
    return false;
  }
  marker->created = CreationTime(GetCurrentProcess());
  marker->routine = reinterpret_cast<uint64_t>(&gesher_robust_kill_routine_v1);
  UnmapViewOfFile(marker);
  // Open for the life of the process; Windows closes it when it ends.
  g_marker = section;
  g_marker_pid = pid;
  return true;
}

long SetRobustList(uintptr_t head, size_t length) {
  if (length != sizeof(robust_list_head)) return errno = EINVAL, -1;
  const DWORD win_tid = GetCurrentThreadId();
  const int32_t tid = static_cast<int32_t>(gettid());
  AcquireSRWLockExclusive(&g_lock);
  size_t i = 0;
  while (i < g_count && g_threads[i].win_tid != win_tid) ++i;
  if (i == g_count) {
    if (g_count == g_capacity) {
      const size_t capacity = g_capacity != 0 ? g_capacity * 2 : 16;
      auto* grown = static_cast<RobustThread*>(
          g_threads == nullptr ? HeapAlloc(GetProcessHeap(), 0, capacity * sizeof(RobustThread))
                               : HeapReAlloc(GetProcessHeap(), 0, g_threads,
                                             capacity * sizeof(RobustThread)));
      if (grown == nullptr) {
        ReleaseSRWLockExclusive(&g_lock);
        return errno = ENOMEM, -1;
      }
      g_threads = grown;
      g_capacity = capacity;
    }
    ++g_count;
  }
  g_threads[i] = {win_tid, tid, head};
  // Without the marker another process's kill cannot let this one walk its
  // lists; the registration itself still holds, as on Linux.
  (void)PublishLocked();
  ReleaseSRWLockExclusive(&g_lock);
  if (InterlockedExchange(&g_atexit, 1) == 0) atexit(&AtExit);
  return 0;
}

bool WriteOut(uintptr_t address, const void* value, size_t size) {
  SIZE_T written = 0;
  return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address), value, size,
                            &written) && written == size;
}

long GetRobustList(int pid, uintptr_t head_out, uintptr_t length_out) {
  const DWORD win_tid = pid == 0 ? GetCurrentThreadId() : gesher::WinTidFromLinuxTid(pid);
  if (pid < 0 || win_tid == 0) return errno = ESRCH, -1;
  uint64_t head = 0;
  bool found = false;
  AcquireSRWLockShared(&g_lock);
  for (size_t i = 0; i < g_count; ++i) {
    if (g_threads[i].win_tid == win_tid) {
      head = g_threads[i].head;
      found = true;
      break;
    }
  }
  ReleaseSRWLockShared(&g_lock);
  if (!found && pid != 0) {
    // A thread of this process with no list reports none. Another process's
    // thread exists but its list is not readable here (Linux: EPERM without
    // ptrace access).
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, win_tid);
    if (thread != nullptr) {
      const DWORD owner = GetProcessIdOfThread(thread);
      CloseHandle(thread);
      if (owner != GetCurrentProcessId()) return errno = EPERM, -1;
    } else {
      HANDLE process = win_tid == static_cast<DWORD>(pid)
                           ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, win_tid)
                           : nullptr;
      if (process == nullptr) return errno = ESRCH, -1;
      const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
      CloseHandle(process);
      return errno = alive ? EPERM : ESRCH, -1;
    }
  }
  const uint64_t length = sizeof(robust_list_head);
  if (!WriteOut(head_out, &head, sizeof(head)) || !WriteOut(length_out, &length, sizeof(length)))
    return errno = EFAULT, -1;
  return 0;
}

bool RobustTryLock(void*) { return TryAcquireSRWLockExclusive(&g_lock) != FALSE; }
void RobustUnlock(void*) { ReleaseSRWLockExclusive(&g_lock); }
// A forked child has no robust list (Linux's copy_process): its parent's
// threads are not its own. It publishes its own marker when it registers.
void RobustChild(void*) {
  g_count = 0;
  if (g_marker != nullptr && gesher::InheritedAtFork(g_marker)) CloseHandle(g_marker);
  g_marker = nullptr;
  g_marker_pid = 0;
  g_process_walked = 0;
  InitializeSRWLock(&g_lock);
}
const gesher::ForkLockOps kRobustOps = {&RobustTryLock, &RobustUnlock, &RobustChild};
const gesher::ForkLockRegistration g_fork_robust_lists(
    gesher::kForkOrderLeaf, "robust futex lists", []() -> void* { return &g_lock; }, &kRobustOps);

}  // namespace

// syscall.cc's anchor links this file wherever it links the futex owner.
extern "C" void gesher_robust_list_anchor_v1() {}

extern "C" __declspec(dllexport) long gesher_robust_list_syscall_v1(long number, intptr_t first,
                                                                    intptr_t second, intptr_t third) {
  if (number == SYS_set_robust_list) {
    return SetRobustList(static_cast<uintptr_t>(first), static_cast<size_t>(second));
  }
  if (number == SYS_get_robust_list) {
    return GetRobustList(static_cast<int>(first), static_cast<uintptr_t>(second),
                         static_cast<uintptr_t>(third));
  }
  return errno = ENOSYS, -1;
}

extern "C" __declspec(dllexport) void gesher_robust_thread_exit_v1() {
  const DWORD win_tid = GetCurrentThreadId();
  RobustThread self{};
  bool found = false;
  AcquireSRWLockExclusive(&g_lock);
  for (size_t i = 0; i < g_count; ++i) {
    if (g_threads[i].win_tid == win_tid) {
      self = g_threads[i];
      g_threads[i] = g_threads[--g_count];
      found = true;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_lock);
  if (found) Walk(self.head, self.tid);
}

extern "C" __declspec(dllexport) void gesher_robust_process_exit_v1() { ProcessExit(); }

// Started in this process by another one's kill(2) (gesher_robust_before_kill_v1).
// The second walk sees the lists as the suspended threads left them; it may
// block on a lock a suspended thread holds, which the killer's bounded wait
// covers.
extern "C" __declspec(dllexport) DWORD WINAPI gesher_robust_kill_routine_v1(void*) {
  WalkAll();
  SuspendOtherThreads();
  WalkAll();
  InterlockedExchange(&g_process_walked, 1);
  return 0;
}

extern "C" __declspec(dllexport) void gesher_robust_before_kill_v1(DWORD pid) {
  if (pid == GetCurrentProcessId()) {
    ProcessExit();
    return;
  }
  wchar_t name[64];
  MarkerName(pid, name);
  HANDLE section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
  if (section == nullptr) return;  // it registered no robust list
  Marker marker{};
  if (const auto* view = static_cast<const Marker*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0,
                                                                  sizeof(Marker)))) {
    marker = *view;
    UnmapViewOfFile(view);
  }
  CloseHandle(section);
  if (marker.routine == 0) return;
  HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                   PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ |
                                   SYNCHRONIZE, FALSE, pid);
  if (process == nullptr) return;
  if (CreationTime(process) == marker.created && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
    HANDLE thread = CreateRemoteThread(process, nullptr, 0,
                                       reinterpret_cast<LPTHREAD_START_ROUTINE>(marker.routine),
                                       nullptr, 0, nullptr);
    if (thread != nullptr) {
      WaitForSingleObject(thread, kRemoteWalkMs);
      CloseHandle(thread);
    }
  }
  CloseHandle(process);
}
