# 0100: The PC's fingerprint reader as a Class 2 sensor through the Windows Biometric Framework (auth track)

Status: proposed (PR #794). The scope question at the end (question 1 of #339) is for the
maintainer. Amends decision 2 of [ADR 0091](0091-biometric-and-device-credential-via-windows-hello.md)
for a fingerprint reader; Windows Hello's verifier stays a device credential only.

An earlier draft reported the sensor as `BIOMETRIC_STRONG` and confirmed keystore-bound
requests, against this record's "One sensor, Class 2" and "Never a key". The code answers
`BIOMETRIC_WEAK` and refuses `operationId` requests with `HW_UNAVAILABLE`.
`getLastAuthenticationTime` stays `BIOMETRIC_NO_AUTHENTICATION`, as ADR 0091 has it: no
confirmation produces a key auth token. Wrapping the keystore's storage with the TPM is a
separate question, outside this record.

## Context

ADR 0091 keeps Windows Hello's `UserConsentVerifier` to `DEVICE_CREDENTIAL`: its result
says only that the signed-in user confirmed, by PIN or by a biometric it does not name,
so it cannot honestly be reported as `AUTHENTICATION_RESULT_TYPE_BIOMETRIC`. #339 asked
which signal would justify `BIOMETRIC_WEAK`, naming WinBio attribution. This record
answers with that signal.

The Windows Biometric Framework's `WinBioVerify` on the fingerprint system pool matches a
finger against the fingerprints enrolled for a given Windows identity. Its success is a
fingerprint match, never a PIN. That is exactly what Android's Class 2 (WEAK) fingerprint
authenticator reports. It binds no key, so it is not Class 3 (STRONG).

## Observed on Windows 11 (Synaptics FS7606, three enrolled fingers)

PowerShell probes (WinBio through P/Invoke, no Gesher code):

1. `WinBioEnumBiometricUnits(WINBIO_TYPE_FINGERPRINT)` lists the reader;
   `WinBioOpenSession(system pool)` succeeds unelevated; `WinBioEnumEnrollments` for the
   user's SID counts three fingers.
2. `WinBioVerify` for the user's SID: an enrolled finger returns a match (about 2 s), and
   a finger that is not enrolled returns `WINBIO_E_NO_MATCH` (0.7 s).
3. **Focus.** A process without a focused window blocks in `WinBioVerify` (10 s, no
   sample, a finger on the reader); `WinBioCancel` from another thread ends it with
   `WINBIO_E_CANCELED`. `WinBioAcquireFocus` is documented for Local System only.
4. **Cross-process owner.** A process (hidden console, as the system server) shows a
   dialog owned by another process's foreground window; the dialog takes focus and
   `WinBioVerify` matches. This is the design below.

## Decision

- **The system server shows the prompt**, as SystemUI does on a phone: a host dialog in
  the `host_dialog_theme.h` style, owned by the requesting app's foreground window
  (the same `ForegroundWindowOf` rule as ADR 0091), so this process has the framework's
  focus. The app never reaches the reader and cannot report a match itself. The prompt
  ends when the app's window is gone. It takes the foreground back only from a top-level
  window that the app's process shows after the prompt started (a FingerprintManager
  app's own dialog coming up over it), only within 1.5 s of the start, and never once
  the keyboard or mouse has been used since: a user who clicks into the app keeps it.
  While the prompt has the focus, Windows' foreground process is the system server, not
  the app. As SystemUI's BiometricPrompt over an app leaves that app on top, a live
  prompt in front (from its start until released, one that is closing included) stands
  for the app it was shown for, over the window it was shown on (the process that asked,
  even where another process's window owns the app's): the app's next request on either
  API is not from the background, and a new prompt replacing one that is still in front
  starts over the same window. That holds only for a request that goes to the reader: a
  BiometricPrompt request that would go to Windows Hello (credential only, or a
  locked-out reader's fallback) is from the background, fast-failing `CANCELED`, as
  Windows Hello's own check would see the system server's prompt in front.
- **One sensor, Class 2.** `AuthService` answers PreAuthInfo's statuses for it:
  `BIOMETRIC_WEAK` succeeds when a finger is enrolled; `BIOMETRIC_STRONG` finds it of
  insufficient strength (`NO_HARDWARE`, as AOSP); no finger is `NONE_ENROLLED`; the
  fingerprint `BiometricManager.Strings`.
- **The prompt**: the app's title, subtitle and description; its negative button
  (`onDialogDismissed(DISMISSED_REASON_NEGATIVE)`), or "Cancel" (`USER_CANCELED`) when the
  device credential is allowed, with "Use PIN", which continues the same session through
  ADR 0091's Windows Hello confirmation (`AUTHENTICATION_RESULT_TYPE_DEVICE_CREDENTIAL`).
  Each finger that does not match is `onAuthenticationFailed()`; after five, the prompt
  ends with `BIOMETRIC_ERROR_LOCKOUT` and the reader stays locked for 30 s (AOSP's timed
  lockout). The five count across prompts and both APIs: each prompt is told how many
  failed fingers are left, so one that reaches the shared lockout shows the lockout
  message before it closes instead of disappearing. A match is
  `AUTHENTICATION_RESULT_TYPE_BIOMETRIC`.
- **FingerprintManager.** The legacy `fingerprint` service (`FingerprintService`) shows the
  same prompt over the app's window and reports through `IFingerprintServiceReceiver`; a
  match is one anonymous fingerprint, never `isStrongBiometric`. It is registered only with
  `FEATURE_FINGERPRINT`, as AOSP's SystemServer does. Both APIs share one failed-attempt
  count and one timed lockout, so neither can be used to reset the other's. The reader has
  one prompt at a time: a prompt on either API ends the other API's reader prompt with
  `CANCELED` (the newer client wins, as AOSP's sensor scheduler cancels the older one), and
  a FingerprintManager request still waiting to show its prompt is canceled the same way.
  As AOSP's `canUseFingerprint`, a FingerprintManager caller that is not in the foreground
  gets `-1` and no callback. The native start, which blocks while it opens the reader and
  shows the prompt, runs outside the services' locks.
- **Confirm-credential stays the credential.** `ACTION_CONFIRM_DEVICE_CREDENTIAL`
  (ADR 0091 decision 9) keeps confirming through Windows Hello; the fingerprint prompt is
  offered to BiometricPrompt and FingerprintManager callers only.
- **Not in the protected runtime.** There the system server runs under a private service
  identity, and `WinBioVerify` would match against that account; no reader is reported,
  as `DeviceCredential` offers no credential there (ADR 0091).
- **Never a key.** A request with an operation id (a `CryptoObject`) is refused before it
  replaces the current prompt or reaches either verifier; `getAuthenticatorIds` stays
  empty and `getLastAuthenticationTime` answers no authentication, so no auth-bound key
  depends on it. That order differs from AOSP on purpose: there, an eligible key-bound
  request replaces the current prompt first. Here it can never be confirmed, so refusing
  it first keeps an ordinary prompt that is up from being canceled for nothing.
- **No enrollment.** Windows Settings enrolls and removes fingers. FingerprintManager's
  `enroll`, `remove` and `removeAll` check AOSP's permissions and answer
  `ERROR_HW_UNAVAILABLE`, so a caller never waits for a callback that cannot come.
- `android.hardware.fingerprint` is declared when the framework lists a reader, enrolled
  or not (docs/system-features.md).
- `winbio.dll` is loaded at run time; without it, or without a reader, nothing changes.
  A query that fails (the Windows Biometric Service disabled or stopped, a policy, an RPC
  error) counts as an unusable reader (`HW_UNAVAILABLE`) only once this process has seen
  a reader; until then the PC is answered as a PC without one (`NO_HARDWARE`), exactly as
  before this record.
- **Availability queries.** Each query opens a synchronous WinBio session, so answers are
  cached for 5 s. Boot asks once: the query that shows the natives are linked seeds the
  cache that `FEATURE_FINGERPRINT` reads, and the system server waits for it at most 5 s
  (the biometric service starts on demand); a slower answer arrives in the background and
  the reader is unavailable until then. A PC whose Plug and Play device tree has no
  biometric device present is answered `NO_HARDWARE` at once, without starting the
  service, so it does not wait. While a prompt's asynchronous session is open, or a
  query is already running, the cached answer stands and no second session is opened.
  A failing query is logged once, and again only when its HRESULT changes.
- **Reader lifetime.** Verification uses an asynchronous WinBio session. Submission and
  cancellation are ordered through the submission's return, and each accepted operation
  retains its callback context until completion. A canceled prompt can finish while
  Windows drains callbacks. The prompt also observes worker termination directly, so
  a failed window-message post cannot strand its terminal result. If closing the native
  session fails, its context is retained and the reader reports unavailable until the
  process restarts; a timeout never frees an operation that Windows may still complete.
  Failed synchronous cleanup of an availability probe also makes the reader unavailable,
  so later queries cannot keep opening sessions after an uncertain close.

## Validation

- `tools/test_auth_service_contracts.py`: the production AuthService, FingerprintService
  and WindowsFingerprint's Java session ownership, with reader, clock and JNI boundaries
  supplied by isolated fixtures. These checks do not exercise a physical reader.
- `winbio_lifecycle_windows_test.cc` includes the production native worker, callback
  ownership, cancellation, release and prompt loop. It uses Windows threads and hidden
  dialogs with a controlled WinBio boundary, and checks the async result, unit schema and
  identity layouts and the WinBio and device-query constants against the Windows SDK.
  `winbio_timer_windows_test.cc` covers prompt timer failures, the owner watcher's
  foreground rules and a prompt in front standing for its owner window, against hidden
  windows with the foreground, clock and last-input queries supplied.
- `tools/i18n/generate.py` and `check.py --check` for the prompt's texts.
- Native source and both native fixtures cross-compile with llvm-mingw, and CI builds and
  runs both fixtures under MSVC `/W4 /WX` on its Windows runners. This controlled boundary
  validation is separate from an APK through BiometricPrompt on Windows/ART with a real
  reader, which remains unverified.

## Question for the maintainer

1. (#339, question 1) Is a `WinBioVerify` fingerprint match of the signed-in Windows
   user accepted as the signal for a Class 2 sensor?
