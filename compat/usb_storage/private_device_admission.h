// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>

namespace gesher::usb_storage {
// Waits for a realm's admission lock while its requester is still waiting.
//
// Each private device request owns one of the authority's 32 pipe instances
// until its worker returns. A realm start (boot, first migration) or stop
// (encrypted save, process tree teardown) holds the admission lock for as long
// as it takes. A plain blocking lock kept the instance of every request queued
// behind it, also after its client had gone (a cancelled splash, a killed
// launcher), until no instance was left for any new client (issue 887).
//
// Returns ERROR_SUCCESS with the lock held, ERROR_CANCELLED once the client
// process has exited, or ERROR_OPERATION_ABORTED once the service is stopping.
// A live client keeps waiting, as before. Any other wait result is returned
// as an error, never as ERROR_SUCCESS. Waiters poll, so admission is not
// strictly first come, first served; the work under the lock is short.
template <class Lockable>
DWORD AcquireAdmission(Lockable& lock, HANDLE stop, HANDLE client, DWORD poll_milliseconds = 50) {
  const HANDLE waits[] = {stop, client};
  for (;;) {
    if (lock.try_lock()) return ERROR_SUCCESS;
    const DWORD waited = WaitForMultipleObjects(2, waits, FALSE, poll_milliseconds);
    if (waited == WAIT_OBJECT_0) return ERROR_OPERATION_ABORTED;
    if (waited == WAIT_OBJECT_0 + 1) return ERROR_CANCELLED;
    if (waited != WAIT_TIMEOUT) {
      const DWORD error = waited == WAIT_FAILED ? GetLastError() : ERROR_INVALID_HANDLE;
      return error != ERROR_SUCCESS ? error : ERROR_INVALID_HANDLE;
    }
  }
}
}  // namespace gesher::usb_storage
