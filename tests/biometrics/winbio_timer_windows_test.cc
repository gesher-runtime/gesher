// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Windows prompt contracts: production PromptProc, Close and control/resource
// ownership, with SetTimer success/failure supplied at compile time. The fixture
// creates hidden real dialogs and delivers WM_TIMER itself; it does not exercise
// Windows timer scheduling, WinBio, verification threads, Next or Release. The
// owner watcher's foreground, clock and last-input queries are supplied too, so
// its foreground rules, and a prompt in front standing for its owner window, run
// against real hidden windows of this process.

#include <windows.h>
#include <stdio.h>

#include <vector>

namespace timer_fixture {

struct TimerCall {
  UINT_PTR id;
  UINT delay;
};

std::vector<TimerCall> calls;
UINT_PTR failed_timer = 0;
bool animations = true;

UINT_PTR WINAPI SetTimer(HWND, UINT_PTR id, UINT delay, TIMERPROC) {
  calls.push_back({id, delay});
  if (id == failed_timer) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
  }
  return id;
}

// Keep the animation cases independent of the Windows runner's preferences.
// Other settings use the real read-only Windows query.
BOOL WINAPI SystemParametersInfoW(UINT action, UINT parameter, PVOID value, UINT flags) {
  if (action == SPI_GETCLIENTAREAANIMATION) {
    *static_cast<BOOL*>(value) = animations ? TRUE : FALSE;
    return TRUE;
  }
  if (action == SPI_GETHIGHCONTRAST) {
    static_cast<HIGHCONTRASTW*>(value)->dwFlags = 0;
    return TRUE;
  }
  return ::SystemParametersInfoW(action, parameter, value, flags);
}

// The owner watcher's view of the desktop: which window is in front, the clock
// and the last keyboard or mouse input, and the prompt's requests for the front.
HWND foreground = nullptr;
DWORD tick = 0;
DWORD last_input = 0;
int foreground_requests = 0;

HWND WINAPI GetForegroundWindow() { return foreground; }

BOOL WINAPI SetForegroundWindow(HWND window) {
  ++foreground_requests;
  foreground = window;
  return TRUE;
}

DWORD WINAPI GetTickCount() { return tick; }

BOOL WINAPI GetLastInputInfo(PLASTINPUTINFO info) {
  info->dwTime = last_input;
  return TRUE;
}

}  // namespace timer_fixture

// No alternate prompt implementation: compile the production translation unit
// with only these declared presentation boundaries replaced in this executable.
#define SetTimer timer_fixture::SetTimer
#define SystemParametersInfoW timer_fixture::SystemParametersInfoW
#define GetForegroundWindow timer_fixture::GetForegroundWindow
#define SetForegroundWindow timer_fixture::SetForegroundWindow
#define GetTickCount timer_fixture::GetTickCount
#define GetLastInputInfo timer_fixture::GetLastInputInfo
#include "../../compat/devices/winbio_win.cc"
#undef GetLastInputInfo
#undef GetTickCount
#undef SetForegroundWindow
#undef GetForegroundWindow
#undef SystemParametersInfoW
#undef SetTimer

namespace {

using namespace gesher::devices::fingerprint;

int checks = 0;
int failures = 0;

void Check(bool ok, const char* message) {
  ++checks;
  if (!ok) ++failures;
  printf("%s %s\n", ok ? "PASS" : "FAIL", message);
}

void Reset(UINT_PTR failed_timer = 0, bool animations = true) {
  timer_fixture::calls.clear();
  timer_fixture::failed_timer = failed_timer;
  timer_fixture::animations = animations;
}

bool RequestedTimer(UINT_PTR id, UINT delay) {
  for (const auto& call : timer_fixture::calls) {
    if (call.id == id && call.delay == delay) return true;
  }
  return false;
}

HWND CreatePrompt(Verification* v, bool expected_ready = true, HWND owner = nullptr) {
  alignas(DWORD) WORD buffer[64] = {};
  auto* tmpl = reinterpret_cast<DLGTEMPLATE*>(buffer);
  tmpl->style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT;
  tmpl->cx = 200;
  tmpl->cy = 168;
  WORD* at = reinterpret_cast<WORD*>(tmpl + 1);
  *at++ = 0;  // no menu
  *at++ = 0;  // default dialog class
  *at++ = 0;  // empty caption
  *at++ = 9;  // font point size
  for (wchar_t ch : L"Segoe UI") *at++ = static_cast<WORD>(ch);
  v->title = L"Timer lifecycle fixture";
  v->credential_allowed = true;
  HWND dialog = CreateDialogIndirectParamW(GetModuleHandleW(nullptr), tmpl, owner, PromptProc,
                                          reinterpret_cast<LPARAM>(v));
  Check(dialog != nullptr, "production prompt creates its native dialog");
  if (dialog == nullptr) return nullptr;
  Check(v->controls_ok == expected_ready,
        expected_ready ? "production initialization creates its controls and owner watcher"
                       : "failed owner watcher marks production initialization incomplete");
  if (!v->controls_ok && expected_ready) {
    DestroyWindow(dialog);
    return nullptr;
  }
  return dialog;
}

void DisposePrompt(HWND dialog) {
  if (IsWindow(dialog)) DestroyWindow(dialog);
  // Production WM_DESTROY posts WM_QUIT. Each test owns its own hidden dialog.
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
  }
}

void CheckClosed(HWND dialog, const Verification& v, const char* message) {
  Check(!IsWindow(dialog), message);
  Check(v.title_font == nullptr && v.glyph_font == nullptr && v.theme.surface == nullptr &&
            v.theme.input == nullptr,
        "production WM_DESTROY releases its fonts and theme brushes");
}

void FadeIn(HWND dialog, Verification* v) {
  for (int i = 0; i < 10 && v->alpha < 255; ++i) {
    SendMessageW(dialog, WM_TIMER, kTimerFadeIn, 0);
  }
  Check(v->alpha == 255, "successful fade-in reaches full opacity");
}

void FailedFadeIn() {
  Reset(kTimerFadeIn);
  Verification v;
  HWND dialog = CreatePrompt(&v);
  if (dialog == nullptr) return;
  Check(v.animate && RequestedTimer(kTimerFadeIn, kFrameMs),
        "the failed fade-in exercises the animated production path");
  BYTE alpha = 0;
  DWORD flags = 0;
  Check(GetLayeredWindowAttributes(dialog, nullptr, &alpha, &flags) != FALSE &&
            (flags & LWA_ALPHA) != 0 && alpha == 255 && v.alpha == 255,
        "a failed fade-in timer leaves the prompt fully opaque");
  Check(IsWindow(dialog), "a failed fade-in keeps the waiting prompt available");
  SendMessageW(dialog, kMsgDone, kCanceled, 0);
  CheckClosed(dialog, v, "a canceled result still closes without a hold timer");
  Check(!RequestedTimer(kTimerHold, kHoldVerifiedMs) &&
            !RequestedTimer(kTimerHold, kHoldLockoutMs),
        "a canceled result does not wait for an animation timer");
  DisposePrompt(dialog);
}

void FailedOwnerTimer() {
  Reset(kTimerOwner);
  Verification v;
  HWND dialog = CreatePrompt(&v, false);
  if (dialog == nullptr) return;
  Check(RequestedTimer(kTimerOwner, 500) && !v.controls_ok,
        "a failed required owner timer reports initialization failure to PromptThread");
  // PromptThread destroys a dialog whose initialization failed, before it starts
  // VerifyThread. This fixture exercises the returned signal and WM_DESTROY only.
  DisposePrompt(dialog);
  CheckClosed(dialog, v, "destroying a rejected initialization releases the partial prompt");
}

void FailedHold(int result, UINT delay, Look look) {
  Reset(kTimerHold);
  Verification v;
  HWND dialog = CreatePrompt(&v);
  if (dialog == nullptr) return;
  SendMessageW(dialog, kMsgDone, static_cast<WPARAM>(result), 0);
  Check(RequestedTimer(kTimerHold, delay) && v.look == look,
        "the terminal result reaches its production hold path");
  CheckClosed(dialog, v, "a failed terminal hold timer closes immediately");
  DisposePrompt(dialog);
}

void FailedFadeOut() {
  Reset(kTimerFadeOut);
  Verification v;
  HWND dialog = CreatePrompt(&v);
  if (dialog == nullptr) return;
  FadeIn(dialog, &v);
  SendMessageW(dialog, kMsgDone, kVerified, 0);
  Check(IsWindow(dialog), "a successful hold timer retains the terminal prompt");
  SendMessageW(dialog, WM_TIMER, kTimerHold, 0);
  Check(RequestedTimer(kTimerFadeOut, kFrameMs), "hold completion starts the production fade-out");
  CheckClosed(dialog, v, "a failed fade-out timer closes immediately");
  DisposePrompt(dialog);
}

void SuccessfulTimers() {
  Reset();
  Verification v;
  HWND dialog = CreatePrompt(&v);
  if (dialog == nullptr) return;
  FadeIn(dialog, &v);
  SendMessageW(dialog, kMsgDone, kVerified, 0);
  Check(IsWindow(dialog) && RequestedTimer(kTimerHold, kHoldVerifiedMs),
        "a verified result retains its configured hold when scheduling succeeds");
  SendMessageW(dialog, kMsgMismatch, 0, 0);
  SendMessageW(dialog, kMsgBadCapture, 0, 0);
  Check(v.look == Look::kVerified,
        "late cosmetic messages cannot replace the terminal presentation");
  Check(!IsWindowEnabled(GetDlgItem(dialog, kIdNegative)) &&
            !IsWindowEnabled(GetDlgItem(dialog, kIdCredential)),
        "terminal controls are disabled during the hold");
  SendMessageW(dialog, WM_TIMER, kTimerHold, 0);
  Check(IsWindow(dialog) && RequestedTimer(kTimerFadeOut, kFrameMs),
        "a successful fade-out timer preserves the animation");
  for (int i = 0; i < 10 && IsWindow(dialog); ++i) {
    SendMessageW(dialog, WM_TIMER, kTimerFadeOut, 0);
  }
  CheckClosed(dialog, v, "successful fade-out frames close the prompt");
  DisposePrompt(dialog);
}

void WithoutAnimation() {
  Reset(0, false);
  Verification v;
  HWND dialog = CreatePrompt(&v);
  if (dialog == nullptr) return;
  Check(!v.animate && v.alpha == 255, "disabled animation starts fully opaque");
  SendMessageW(dialog, kMsgDone, kLockout, 0);
  Check(IsWindow(dialog) && RequestedTimer(kTimerHold, kHoldLockoutMs),
        "disabled animation still preserves the lockout status hold");
  SendMessageW(dialog, WM_TIMER, kTimerHold, 0);
  Check(!RequestedTimer(kTimerFadeOut, kFrameMs), "disabled animation needs no fade-out timer");
  CheckClosed(dialog, v, "the held prompt closes directly when animation is disabled");
  DisposePrompt(dialog);
}

// A hidden top-level window of this process: the app's window in the owner cases.
HWND AppWindow() {
  return CreateWindowExW(0, L"STATIC", L"app window", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                         GetModuleHandleW(nullptr), nullptr);
}

enum class Front { kNewWindow, kStartWindow, kPrompt };

// One owner watcher tick: whether the prompt took the foreground back.
bool Reclaims(Front front, DWORD elapsed, bool input_after_start, bool finished = false,
              DWORD second_tick = 0) {
  Reset();
  timer_fixture::tick = 10000;
  timer_fixture::last_input = 9000;
  timer_fixture::foreground_requests = 0;
  HWND owner = AppWindow();
  Verification v;
  v.owner = owner;
  HWND dialog = CreatePrompt(&v);
  if (owner == nullptr || dialog == nullptr) {
    Check(false, "owner watcher fixture windows");
    if (owner != nullptr) DestroyWindow(owner);
    DisposePrompt(dialog);
    return false;
  }
  Check(v.reclaim_foreground && v.owner_pid == GetCurrentProcessId() && !v.owner_windows.empty(),
        "the owner watcher notes the app's windows as the prompt starts");
  HWND late = AppWindow();  // shown by the app after the prompt started
  timer_fixture::foreground = front == Front::kNewWindow ? late
                              : front == Front::kStartWindow ? owner
                                                             : dialog;
  if (input_after_start) timer_fixture::last_input = timer_fixture::tick + 1;
  if (finished) v.requested.store(kCanceled);
  timer_fixture::tick += elapsed;
  SendMessageW(dialog, WM_TIMER, kTimerOwner, 0);
  if (second_tick != 0) {
    // A later tick, with the app's new window in front again and no new input.
    timer_fixture::foreground = late;
    timer_fixture::tick += second_tick;
    SendMessageW(dialog, WM_TIMER, kTimerOwner, 0);
  }
  const bool reclaimed = timer_fixture::foreground_requests > 0;
  DisposePrompt(dialog);
  DestroyWindow(late);
  DestroyWindow(owner);
  timer_fixture::foreground = nullptr;
  return reclaimed;
}

void OwnerForeground() {
  Check(Reclaims(Front::kNewWindow, 500, false),
        "a window the app shows right after the prompt: the prompt takes the foreground back");
  Check(!Reclaims(Front::kStartWindow, 500, false),
        "the app's own window, there before the prompt, keeps the foreground (the user went to it)");
  Check(!Reclaims(Front::kNewWindow, 500, true),
        "after keyboard or mouse input since the start, the prompt never takes the foreground");
  Check(!Reclaims(Front::kNewWindow, 500, true, false, 500),
        "once the user has acted, later ticks do not take the foreground either");
  Check(!Reclaims(Front::kNewWindow, kOwnerSettleMs + 1, false),
        "after the settle period, a new app window keeps the foreground");
  Check(Reclaims(Front::kNewWindow, kOwnerSettleMs, false),
        "the settle period includes its last millisecond");
  Check(!Reclaims(Front::kNewWindow, 500, false, true),
        "a prompt that is closing does not take the foreground");
  Check(!Reclaims(Front::kPrompt, 500, false), "the prompt in front needs nothing");
}

// A reader prompt in front stands for the app window that owns it: the app's
// next request, or one replacing a prompt still closing, finds its window in
// front, and Java can tell whose prompt has the focus.
void PromptStandsForOwner() {
  Reset();
  const DWORD self = GetCurrentProcessId();
  HWND owner = AppWindow();
  Verification v;
  v.owner = owner;
  v.requester = self;
  HWND dialog = CreatePrompt(&v, true, owner);
  // A window of this process that is owned by the app's window but is no prompt.
  HWND other = CreateWindowExW(0, L"STATIC", L"owned", WS_POPUP, 0, 0, 10, 10, owner, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
  if (owner == nullptr || dialog == nullptr || other == nullptr) {
    Check(false, "prompt owner fixture windows");
  } else {
    DWORD requester = 0;
    Check(FindPromptWindow(dialog, &requester) && requester == self &&
              GetWindow(dialog, GW_OWNER) == owner,
          "a prompt is known as this process's reader prompt, with its requester, while it exists");
    Check(AppWindowFor(dialog) == owner, "the prompt stands for the app window that owns it");
    Check(AppWindowFor(owner) == owner && AppWindowFor(other) == other,
          "the app's window, and an owned window that is no prompt, stand for themselves");

    timer_fixture::foreground = dialog;
    Check(ForegroundPromptOwner() == self,
          "with the prompt in front, its owner's process is the prompt's owner");
    Check(ForegroundWindowOf(self) == owner,
          "with the prompt in front, the owner's foreground window is the app's window");
    Check(ForegroundWindowOf(self + 4) == nullptr,
          "the prompt in front is no other process's foreground window");

    timer_fixture::foreground = owner;
    Check(ForegroundPromptOwner() == 0 && ForegroundWindowOf(self) == owner,
          "with the app's window in front, no prompt is in front");
    timer_fixture::foreground = other;
    Check(ForegroundPromptOwner() == 0,
          "an owned window that is no prompt does not count as a prompt in front");
  }
  DisposePrompt(dialog);
  Check(!FindPromptWindow(dialog, nullptr), "a destroyed prompt is forgotten");
  timer_fixture::foreground = dialog;
  Check(ForegroundPromptOwner() == 0, "a destroyed prompt's handle stands for nothing");
  if (other != nullptr) DestroyWindow(other);
  if (owner != nullptr) DestroyWindow(owner);

  // The prompt stands for the process it was shown for, not for whichever process
  // owns the window it was shown over: an app's window can be owned by another
  // process's window, whose root owner is then the prompt's owner.
  Reset();
  const DWORD asker = self + 4;  // the requesting app; the owner window is this process's
  HWND shared = AppWindow();
  Verification over;
  over.owner = shared;
  over.requester = asker;
  HWND foreign = CreatePrompt(&over, true, shared);
  if (shared == nullptr || foreign == nullptr) {
    Check(false, "cross-process owner fixture windows");
  } else {
    timer_fixture::foreground = foreign;
    Check(ForegroundPromptOwner() == asker,
          "with the prompt in front, the prompt's owner is the process it was shown for");
    Check(ForegroundWindowOf(asker) == shared,
          "a new prompt for the requester starts over the window the prompt was shown over");
    Check(ForegroundWindowOf(self) == nullptr,
          "the owner window's own process does not stand in front through another's prompt");
    timer_fixture::foreground = shared;
    Check(ForegroundPromptOwner() == 0 && ForegroundWindowOf(self) == shared,
          "with the owner window in front, it is its own process's again");
  }
  DisposePrompt(foreign);
  timer_fixture::foreground = foreign;
  Check(ForegroundPromptOwner() == 0, "a destroyed prompt stands for no requester");
  if (shared != nullptr) DestroyWindow(shared);

  // A prompt without an owner window stands for nothing (its app is gone).
  Reset();
  Verification orphan;
  orphan.requester = self;
  HWND alone = CreatePrompt(&orphan);
  timer_fixture::foreground = alone;
  Check(alone != nullptr && AppWindowFor(alone) == nullptr && ForegroundPromptOwner() == 0 &&
            ForegroundWindowOf(self) == nullptr,
        "a prompt without an owner is nobody's foreground window");
  DisposePrompt(alone);
  timer_fixture::foreground = nullptr;
}

}  // namespace

int main() {
  FailedFadeIn();
  FailedOwnerTimer();
  FailedHold(kVerified, kHoldVerifiedMs, Look::kVerified);
  FailedHold(kLockout, kHoldLockoutMs, Look::kLockout);
  FailedFadeOut();
  SuccessfulTimers();
  WithoutAnimation();
  OwnerForeground();
  PromptStandsForOwner();
  printf("WinBio prompt timer contracts: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
