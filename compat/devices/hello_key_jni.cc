// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Gesher (devices track, ADR 0102 step 2): com.gesher.server.WindowsHelloKeys'
// natives over hello_key_win.h. Registered by register_gesher_devices
// (devices_jni.cc). No callbacks into Java and no attached native threads: the
// backend's own daemon thread blocks in nativeAwait.

#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>

#include <string>
#include <vector>

#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "hello_key_win.h"

namespace android {

namespace {

namespace hello_key = gesher::devices::hello_key;
using gesher::jni::SetIntElement;

hello_key::Operation* FromHandle(jlong handle) {
  return reinterpret_cast<hello_key::Operation*>(static_cast<intptr_t>(handle));
}

// A new byte[] with `bytes`, or null for none. On an allocation failure the
// VM's OutOfMemoryError is pending and null is returned.
jbyteArray ByteArrayOf(JNIEnv* env, const std::vector<uint8_t>& bytes) {
  if (bytes.empty()) return nullptr;
  jbyteArray array = env->NewByteArray(static_cast<jsize>(bytes.size()));
  if (array == nullptr) return nullptr;
  env->SetByteArrayRegion(array, 0, static_cast<jsize>(bytes.size()),
                          reinterpret_cast<const jbyte*>(bytes.data()));
  return array;
}

jint WindowsHelloKeys_supported(JNIEnv* env, jclass, jintArray hrOut) {
  HRESULT hr = S_OK;
  int supported = hello_key::Supported(&hr);
  SetIntElement(env, hrOut, 0, static_cast<jint>(hr));
  return supported;
}

jbyteArray WindowsHelloKeys_open(JNIEnv* env, jclass, jstring name, jintArray out) {
  std::wstring text = gesher::jni::WideStringOf(env, name);
  if (env->ExceptionCheck()) return nullptr;
  std::vector<uint8_t> spki;
  HRESULT hr = S_OK;
  int result = hello_key::Open(text.c_str(), text.size(), &spki, &hr);
  SetIntElement(env, out, 0, result);
  SetIntElement(env, out, 1, static_cast<jint>(hr));
  return result == hello_key::kSuccess ? ByteArrayOf(env, spki) : nullptr;
}

jint WindowsHelloKeys_delete(JNIEnv* env, jclass, jstring name, jintArray hrOut) {
  std::wstring text = gesher::jni::WideStringOf(env, name);
  if (env->ExceptionCheck()) return hello_key::kFailed;
  HRESULT hr = S_OK;
  int result = hello_key::Delete(text.c_str(), text.size(), &hr);
  SetIntElement(env, hrOut, 0, static_cast<jint>(hr));
  return result;
}

jlong Started(JNIEnv* env, hello_key::Operation* op, int failure, HRESULT hr, jintArray out,
              const char* what, jint pid) {
  SetIntElement(env, out, 0, op != nullptr ? hello_key::kSuccess : failure);
  SetIntElement(env, out, 1, static_cast<jint>(hr));
  if (op == nullptr) {
    ALOGW("hello-key: %s for pid %d did not start: result %d, HRESULT 0x%08lX", what,
          static_cast<int>(pid), failure, static_cast<unsigned long>(hr));
    return 0;
  }
  return static_cast<jlong>(reinterpret_cast<intptr_t>(op));
}

jlong WindowsHelloKeys_startCreate(JNIEnv* env, jclass, jint pid, jstring name,
                                   jboolean replace, jintArray out) {
  std::wstring text = gesher::jni::WideStringOf(env, name);
  if (env->ExceptionCheck()) return 0;
  int failure = hello_key::kSuccess;
  HRESULT hr = S_OK;
  hello_key::Operation* op = hello_key::StartCreate(static_cast<DWORD>(pid), text.c_str(),
                                                    text.size(), replace == JNI_TRUE, &failure,
                                                    &hr);
  return Started(env, op, failure, hr, out, "create", pid);
}

jlong WindowsHelloKeys_startSign(JNIEnv* env, jclass, jint pid, jstring name, jbyteArray data,
                                 jintArray out) {
  std::wstring text = gesher::jni::WideStringOf(env, name);
  if (env->ExceptionCheck()) return 0;
  std::vector<uint8_t> bytes;
  if (data != nullptr) {
    bytes.resize(static_cast<size_t>(env->GetArrayLength(data)));
    if (!bytes.empty()) {
      env->GetByteArrayRegion(data, 0, static_cast<jsize>(bytes.size()),
                              reinterpret_cast<jbyte*>(bytes.data()));
    }
  }
  int failure = hello_key::kSuccess;
  HRESULT hr = S_OK;
  hello_key::Operation* op =
      hello_key::StartSign(static_cast<DWORD>(pid), text.c_str(), text.size(),
                           bytes.empty() ? nullptr : bytes.data(), bytes.size(), &failure, &hr);
  return Started(env, op, failure, hr, out, "sign", pid);
}

jbyteArray WindowsHelloKeys_await(JNIEnv* env, jclass, jlong handle, jintArray out) {
  if (handle == 0) {
    SetIntElement(env, out, 0, hello_key::kFailed);
    SetIntElement(env, out, 1, static_cast<jint>(E_INVALIDARG));
    return nullptr;
  }
  std::vector<uint8_t> bytes;
  HRESULT hr = S_OK;
  int result = hello_key::Await(FromHandle(handle), &bytes, &hr);
  SetIntElement(env, out, 0, result);
  SetIntElement(env, out, 1, static_cast<jint>(hr));
  return result == hello_key::kSuccess ? ByteArrayOf(env, bytes) : nullptr;
}

void WindowsHelloKeys_cancel(JNIEnv*, jclass, jlong handle) {
  if (handle != 0) hello_key::Cancel(FromHandle(handle));
}

void WindowsHelloKeys_release(JNIEnv*, jclass, jlong handle) {
  if (handle != 0) hello_key::Release(FromHandle(handle));
}

const JNINativeMethod gMethods[] = {
    {"nativeSupported", "([I)I", GESHER_JNI(WindowsHelloKeys_supported)},
    {"nativeOpen", "(Ljava/lang/String;[I)[B", GESHER_JNI(WindowsHelloKeys_open)},
    {"nativeDelete", "(Ljava/lang/String;[I)I", GESHER_JNI(WindowsHelloKeys_delete)},
    {"nativeStartCreate", "(ILjava/lang/String;Z[I)J", GESHER_JNI(WindowsHelloKeys_startCreate)},
    {"nativeStartSign", "(ILjava/lang/String;[B[I)J", GESHER_JNI(WindowsHelloKeys_startSign)},
    {"nativeAwait", "(J[I)[B", GESHER_JNI(WindowsHelloKeys_await)},
    {"nativeCancel", "(J)V", GESHER_JNI(WindowsHelloKeys_cancel)},
    {"nativeRelease", "(J)V", GESHER_JNI(WindowsHelloKeys_release)},
};

}  // namespace

int register_gesher_hello_keys(JNIEnv* env) {
  return RegisterGesherNatives(env, "com/gesher/server/WindowsHelloKeys", gMethods,
                               NELEM(gMethods));
}

}  // namespace android
