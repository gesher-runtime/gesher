// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Gesher (devices track, ADR 0102 step 2): Windows Hello keys through
// Windows.Security.Credentials.KeyCredentialManager, by its ABI as the other
// device natives call WinRT (winrt.h). For com.gesher.server.WindowsHelloKeys.
//
// Availability, open and delete show no UI. Create and sign show Windows
// Hello's own dialog; they start only for a process whose window is in the
// foreground, and the dialog is brought in front of that window (the plain
// calls have no owner before the window-owned variants are published, ADR 0102
// "Windows mechanisms"). Nothing here reports success without Windows' own
// KeyCredentialStatus.Success, and a status Windows adds later is a failure.
#pragma once

#include <windows.h>
#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "winrt.h"

namespace gesher::devices::hello_key {

// Results. 0..6 are Windows' KeyCredentialStatus; the others are Gesher's.
enum Result : int {
  kSuccess = 0,
  kUnknownError = 1,
  kNotFound = 2,
  kUserCanceled = 3,
  kUserPrefersPassword = 4,
  kAlreadyExists = 5,          // CredentialAlreadyExists
  kSecurityDeviceLocked = 6,
  kCanceled = 7,               // Cancel ended the operation (or Windows ignored it, see Await)
  kNotForeground = 8,          // the process had no foreground window: no dialog was shown
  kFailed = -1,                // an HRESULT (*hr), or a status this code does not know
};

// Gesher's own limits on what it passes to Windows (its names are short, its
// challenges 32 bytes). Longer input is E_INVALIDARG, before any Windows call.
constexpr size_t kMaxNameLength = 256;
constexpr size_t kMaxSignBytes = 64 * 1024;

// How long the calls without UI wait for Windows before canceling.
constexpr DWORD kQuietTimeoutMs = 5000;

// How long Await keeps waiting for Windows to end a dialog after Cancel.
constexpr DWORD kCancelGraceMs = 5000;

// How long after the start Await looks for Windows Hello's dialog to bring it
// in front of the owner.
constexpr DWORD kFrontWindowMs = 3000;

// KeyCredentialManager.IsSupportedAsync: 1 supported, 0 not, -1 when the
// query failed (*hr says why). No UI.
int Supported(HRESULT* hr);

// OpenAsync(name), then the credential's public key as an X.509
// SubjectPublicKeyInfo. No UI. *spki is filled on kSuccess only.
int Open(const wchar_t* name, size_t length, std::vector<uint8_t>* spki, HRESULT* hr);

// DeleteAsync(name): kSuccess, or kFailed with Windows' HRESULT (also for a
// name that does not exist). No UI.
int Delete(const wchar_t* name, size_t length, HRESULT* hr);

struct Operation;

// RequestCreateAsync(name, ReplaceExisting when `replace`, else FailIfExists)
// for process `pid`, which must own the foreground window. Null on failure,
// with the Result in *failure (kNotForeground: no dialog) and *hr.
Operation* StartCreate(DWORD pid, const wchar_t* name, size_t length, bool replace, int* failure,
                       HRESULT* hr);

// OpenAsync(name) without UI, then RequestSignAsync(data) for process `pid`,
// which must own the foreground window. Null on failure, with *failure
// (kNotFound when the credential is gone, kNotForeground) and *hr.
Operation* StartSign(DWORD pid, const wchar_t* name, size_t name_length, const uint8_t* data,
                     size_t size, int* failure, HRESULT* hr);

// Blocks until the dialog ends; a user may take minutes, so there is no
// time-out until Cancel. On kSuccess *out is the new credential's public key
// (SPKI) for a create, the signature for a sign; it is empty otherwise.
//
// After Cancel the wait is bounded: when Windows has not ended the operation
// within `cancel_grace_ms`, it is abandoned and Await returns kCanceled; its
// late result is never read. An abandoned create may still finish inside
// Windows, so after a create that ends kCanceled or kFailed the caller (the
// root of ADR 0102 step 3) calls Delete(name), which shows no UI, so that
// orphaned credentials do not pile up in the user's container.
int Await(Operation* op, std::vector<uint8_t>* out, HRESULT* hr,
          DWORD cancel_grace_ms = kCancelGraceMs);

// Thread-safe and idempotent until Release: asks Windows to cancel and starts
// Await's grace period, also when Windows refuses the request.
void Cancel(Operation* op);

// Releases the operation once Await has returned.
void Release(Operation* op);

namespace internal {

// What the backend reaches outside itself. The defaults are Windows';
// hello_key_windows_test.cc replaces them with fakes.
struct Boundary {
  // winrt::GetActivationFactory.
  HRESULT (*activation_factory)(const wchar_t* class_name, const IID& iid, void** factory);
  // The root owner of `pid`'s foreground window, or null (hello::OwnerWindow).
  HWND (*owner_window)(DWORD pid);
  // Windows Hello's dialog ("Credential Dialog Xaml Host"), or null.
  HWND (*prompt_window)();
  // Puts `prompt` in front while `owner` (of process `pid`) is in the
  // foreground; true once the prompt is the foreground window.
  bool (*bring_to_front)(HWND prompt, HWND owner, DWORD pid);
};

// The boundary in use, and replacing it (tests only, with no call running).
Boundary CurrentBoundary();
void SetBoundary(const Boundary& boundary);
Boundary WindowsBoundary();

}  // namespace internal

}  // namespace gesher::devices::hello_key
