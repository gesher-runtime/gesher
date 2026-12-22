// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// The private device authority's realm admission wait (issue 887): a queued
// request leaves when its client exits or the service stops, and otherwise
// keeps waiting until the realm's lock is free.
#include "../../compat/usb_storage/private_device_admission.h"
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using gesher::usb_storage::AcquireAdmission;
void Check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Event {
  HANDLE value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Event() { Check(value != nullptr, "create event"); }
  Event(const Event&) = delete;
  Event& operator=(const Event&) = delete;
  ~Event() { CloseHandle(value); }
};
// Signals |event| after |milliseconds| on another thread.
std::thread SignalLater(HANDLE event, DWORD milliseconds) {
  return std::thread([event, milliseconds] { Sleep(milliseconds); SetEvent(event); });
}
// Holds |lock| from another thread until |release| is signalled.
std::thread HoldUntil(std::mutex& lock, HANDLE held, HANDLE release) {
  return std::thread([&lock, held, release] {
    std::lock_guard guard(lock);
    SetEvent(held);
    // Bounded, so an admission that blocks fails a check instead of hanging.
    WaitForSingleObject(release, 10000);
  });
}
}  // namespace

int wmain() try {
  {  // A free lock is taken at once.
    std::mutex lock; Event stop, client;
    std::unique_lock guard(lock, std::defer_lock);
    Check(AcquireAdmission(guard, stop.value, client.value) == ERROR_SUCCESS && guard.owns_lock(), "free lock");
  }
  {  // A live client waits until the holder releases the lock.
    std::mutex lock; Event stop, client, held, release;
    std::thread holder = HoldUntil(lock, held.value, release.value);
    Check(WaitForSingleObject(held.value, 5000) == WAIT_OBJECT_0, "holder started");
    std::thread releaser = SignalLater(release.value, 400);
    const ULONGLONG begin = GetTickCount64();
    std::unique_lock guard(lock, std::defer_lock);
    const DWORD status = AcquireAdmission(guard, stop.value, client.value);
    const ULONGLONG waited = GetTickCount64() - begin;
    releaser.join(); holder.join();
    Check(status == ERROR_SUCCESS && guard.owns_lock(), "live client admitted after release");
    Check(waited >= 300, "live client kept waiting while the lock was held");
  }
  {  // A client that exits while queued leaves without the lock.
    std::mutex lock; Event stop, client, held, release;
    std::thread holder = HoldUntil(lock, held.value, release.value);
    Check(WaitForSingleObject(held.value, 5000) == WAIT_OBJECT_0, "holder started");
    std::thread exiting = SignalLater(client.value, 150);
    std::unique_lock guard(lock, std::defer_lock);
    const ULONGLONG begin = GetTickCount64();
    const DWORD status = AcquireAdmission(guard, stop.value, client.value);
    const ULONGLONG waited = GetTickCount64() - begin;
    exiting.join(); SetEvent(release.value); holder.join();
    Check(status == ERROR_CANCELLED && !guard.owns_lock(), "exited client cancelled");
    Check(waited < 3000, "exited client left promptly");
  }
  {  // A real exited process is a client that has gone.
    std::mutex lock; Event stop, held, release;
    std::thread holder = HoldUntil(lock, held.value, release.value);
    Check(WaitForSingleObject(held.value, 5000) == WAIT_OBJECT_0, "holder started");
    wchar_t command[] = L"cmd.exe /c exit 0";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    Check(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
        &startup, &process) != FALSE, "start client process");
    CloseHandle(process.hThread);
    std::unique_lock guard(lock, std::defer_lock);
    const DWORD status = AcquireAdmission(guard, stop.value, process.hProcess);
    CloseHandle(process.hProcess); SetEvent(release.value); holder.join();
    Check(status == ERROR_CANCELLED && !guard.owns_lock(), "exited process cancelled");
  }
  {  // A stopping service ends the wait.
    std::mutex lock; Event stop, client, held, release;
    std::thread holder = HoldUntil(lock, held.value, release.value);
    Check(WaitForSingleObject(held.value, 5000) == WAIT_OBJECT_0, "holder started");
    std::thread stopping = SignalLater(stop.value, 150);
    std::unique_lock guard(lock, std::defer_lock);
    const DWORD status = AcquireAdmission(guard, stop.value, client.value);
    stopping.join(); SetEvent(release.value); holder.join();
    Check(status == ERROR_OPERATION_ABORTED && !guard.owns_lock(), "service stop aborts the wait");
  }
  {  // An invalid handle is reported, not waited on forever.
    std::mutex lock; Event stop, held, release;
    std::thread holder = HoldUntil(lock, held.value, release.value);
    Check(WaitForSingleObject(held.value, 5000) == WAIT_OBJECT_0, "holder started");
    std::unique_lock guard(lock, std::defer_lock);
    const DWORD status = AcquireAdmission(guard, stop.value, nullptr);
    SetEvent(release.value); holder.join();
    Check(status != ERROR_SUCCESS && !guard.owns_lock(), "invalid client handle fails");
  }
  std::puts("private device admission: ok");
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "private device admission test failed: %s\n", error.what());
  return 1;
}
