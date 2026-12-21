// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Gesher (devices track, ADR 0100): com.gesher.server.WindowsFingerprint's
// natives over winbio_win.h. Registered by register_gesher_devices
// (devices_jni.cc). No callbacks into Java and no attached native threads:
// WindowsFingerprint's own daemon thread blocks in nativeNext.

#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>

#include <atomic>
#include <string>

#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "winbio_win.h"

namespace android {

namespace {

namespace fingerprint = gesher::devices::fingerprint;

// nativeStart's failure reasons, as WindowsFingerprint.java reads out[1].
constexpr jint kReasonNotForeground = 1;
constexpr jint kReasonWindows = 2;

using gesher::jni::SetIntElement;

fingerprint::Verification* FromHandle(jlong handle) {
  return reinterpret_cast<fingerprint::Verification*>(static_cast<intptr_t>(handle));
}

// A Java string as UTF-16 in *text; `present` is false for null. False when the VM
// could not give the characters: an OutOfMemoryError is then pending, and the
// caller makes no further JNI call before it returns to Java.
bool Text(JNIEnv* env, jstring value, std::wstring* text, bool* present) {
  *present = value != nullptr;
  *text = gesher::jni::WideStringOf(env, value);
  return !env->ExceptionCheck();
}

// The availability failure last logged (S_OK: none since the last answer). Apps
// poll availability: a repeated failure is logged when its HRESULT changes.
std::atomic<HRESULT> availability_failure{S_OK};

jint WindowsFingerprint_availability(JNIEnv* env, jclass, jintArray hrOut) {
  HRESULT hr = S_OK;
  int availability = fingerprint::Availability(&hr);
  SetIntElement(env, hrOut, 0, static_cast<jint>(hr));
  // A failure without an HRESULT is told apart from S_OK, which marks none.
  const HRESULT failure = FAILED(hr) ? hr : E_UNEXPECTED;
  if (availability >= 0) {
    availability_failure.store(S_OK);
  } else if (availability_failure.exchange(failure) != failure) {
    ALOGW("fingerprint: availability query failed: HRESULT 0x%08lX",
          static_cast<unsigned long>(hr));
  }
  return availability;
}

jint WindowsFingerprint_foregroundPromptOwner(JNIEnv*, jclass) {
  return static_cast<jint>(fingerprint::ForegroundPromptOwner());
}

jlong WindowsFingerprint_start(JNIEnv* env, jclass, jint pid, jstring title, jstring subtitle,
                               jstring description, jstring negative,
                               jboolean credentialAllowed, jint attemptsLeft,
                               jintArray out) {
  bool has_title = false, has_subtitle = false, has_description = false, has_negative = false;
  std::wstring title_text, subtitle_text, description_text, negative_text;
  if (!Text(env, title, &title_text, &has_title) ||
      !Text(env, subtitle, &subtitle_text, &has_subtitle) ||
      !Text(env, description, &description_text, &has_description) ||
      !Text(env, negative, &negative_text, &has_negative)) {
    return 0;  // the pending OutOfMemoryError reaches WindowsFingerprint.verify
  }
  fingerprint::Prompt prompt{};
  prompt.title = title_text.c_str();
  prompt.subtitle = has_subtitle ? subtitle_text.c_str() : nullptr;
  prompt.description = has_description ? description_text.c_str() : nullptr;
  prompt.negative = has_negative ? negative_text.c_str() : nullptr;
  prompt.credential_allowed = credentialAllowed == JNI_TRUE;
  prompt.max_failed_attempts = static_cast<int>(attemptsLeft);
  fingerprint::StartFailure failure = fingerprint::StartFailure::kNone;
  HRESULT hr = S_OK;
  fingerprint::Verification* v =
      fingerprint::Start(static_cast<DWORD>(pid), prompt, &failure, &hr);
  SetIntElement(env, out, 0, static_cast<jint>(hr));
  if (v == nullptr) {
    jint reason = failure == fingerprint::StartFailure::kNotForeground ? kReasonNotForeground
                                                                       : kReasonWindows;
    SetIntElement(env, out, 1, reason);
    ALOGW("fingerprint: prompt for pid %d not shown: %s, HRESULT 0x%08lX",
          static_cast<int>(pid),
          reason == kReasonNotForeground ? "not in the foreground" : "Windows refused",
          static_cast<unsigned long>(hr));
    return 0;
  }
  return static_cast<jlong>(reinterpret_cast<intptr_t>(v));
}

jint WindowsFingerprint_next(JNIEnv*, jclass, jlong handle) {
  return handle != 0 ? fingerprint::Next(FromHandle(handle)) : fingerprint::kFailed;
}

void WindowsFingerprint_cancel(JNIEnv*, jclass, jlong handle) {
  if (handle != 0) fingerprint::Cancel(FromHandle(handle));
}

void WindowsFingerprint_release(JNIEnv*, jclass, jlong handle) {
  if (handle != 0) fingerprint::Release(FromHandle(handle));
}

const JNINativeMethod gMethods[] = {
    {"nativeAvailability", "([I)I", GESHER_JNI(WindowsFingerprint_availability)},
    {"nativeStart",
     "(ILjava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ZI[I)J",
     GESHER_JNI(WindowsFingerprint_start)},
    {"nativeForegroundPromptOwner", "()I",
     GESHER_JNI(WindowsFingerprint_foregroundPromptOwner)},
    {"nativeNext", "(J)I", GESHER_JNI(WindowsFingerprint_next)},
    {"nativeCancel", "(J)V", GESHER_JNI(WindowsFingerprint_cancel)},
    {"nativeRelease", "(J)V", GESHER_JNI(WindowsFingerprint_release)},
};

}  // namespace

int register_gesher_fingerprint(JNIEnv* env) {
  return RegisterGesherNatives(env, "com/gesher/server/WindowsFingerprint", gMethods,
                               NELEM(gMethods));
}

}  // namespace android
