/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// com.gesher.server.WindowsHost's natives for the installed device's clipboard
// (brokered_clipboard_wire.h). One connection to binderd per system server,
// opened on first use and again after it fails or was closed idle (its host and
// binderd's relay poll the pipe while it is open); requests are serialized.
#include "brokered_clipboard.h"
#include "brokered_clipboard_wire.h"
#include <gesher/binder_endpoint.h>
#include <jni.h>
#include <mutex>
#include <new>
#include <vector>

namespace {

std::mutex g_lock;
HANDLE g_pipe = INVALID_HANDLE_VALUE;  // guarded by g_lock
// After a new connection failed, no other is opened before this tick: each one
// asks binderd to start a host process, and the poller asks four times a second.
ULONGLONG g_retry_after = 0;  // guarded by g_lock
constexpr ULONGLONG kRetryMs = 5000;
// When the open connection last finished a request.
ULONGLONG g_used = 0;  // guarded by g_lock

void CloseLocked() {
  if (g_pipe != INVALID_HANDLE_VALUE) CloseHandle(g_pipe);
  g_pipe = INVALID_HANDLE_VALUE;
}

// The reply's payload for kOk; false for any other status or a failed connection.
bool Request(uint32_t op, const std::vector<uint8_t>& payload, std::vector<uint8_t>* reply) {
  namespace broker = gesher::windows::clipboard_broker;
  std::lock_guard<std::mutex> guard(g_lock);
  // A connection that worked before may have lost its host (it ends with an
  // invalid frame or a stopped desktop session): reopen it once. Every
  // request is safe to repeat; a repeated write publishes the same clip again.
  for (int attempt = 0; attempt < 2; ++attempt) {
    const bool fresh = g_pipe == INVALID_HANDLE_VALUE;
    if (fresh) {
      if (GetTickCount64() < g_retry_after) return false;
      g_pipe = gesher::binder_endpoint::OpenClipboardBroker();
    }
    if (g_pipe == INVALID_HANDLE_VALUE) {
      g_retry_after = GetTickCount64() + kRetryMs;
      return false;
    }
    int32_t status = broker::kFailed;
    const bool exchanged = broker::Exchange(g_pipe, op, payload, &status, reply);
    g_used = GetTickCount64();
    if (exchanged) {
      if (status == broker::kInvalid) CloseLocked();  // the host ends the connection
      return status == broker::kOk;
    }
    CloseLocked();
    if (fresh) {
      g_retry_after = GetTickCount64() + kRetryMs;
      return false;
    }
  }
  return false;
}

}  // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_gesher_server_WindowsHost_nativeBrokeredClipboard(JNIEnv*, jclass) {
  return gesher::binder_endpoint::UsesBrokeredClipboard() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jbyteArray JNICALL
Java_com_gesher_server_WindowsHost_nativeBrokeredClipboardExchange(JNIEnv* env, jclass,
    jint op, jbyteArray jpayload) {
  namespace broker = gesher::windows::clipboard_broker;
  try {
    std::vector<uint8_t> payload, reply;
    if (jpayload != nullptr) {
      const jsize size = env->GetArrayLength(jpayload);
      if (size < 0 || static_cast<uint64_t>(size) > broker::kMaxRequestPayload) return nullptr;
      payload.resize(static_cast<size_t>(size));
      if (size) env->GetByteArrayRegion(jpayload, 0, size, reinterpret_cast<jbyte*>(payload.data()));
      if (env->ExceptionCheck()) return nullptr;
    }
    if (op < static_cast<jint>(broker::kState) || op > static_cast<jint>(broker::kClear) ||
        !Request(static_cast<uint32_t>(op), payload, &reply)) return nullptr;
    jbyteArray result = env->NewByteArray(static_cast<jsize>(reply.size()));
    if (result != nullptr && !reply.empty()) {
      env->SetByteArrayRegion(result, 0, static_cast<jsize>(reply.size()),
                              reinterpret_cast<const jbyte*>(reply.data()));
    }
    return result;
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

// BrokeredClipboard's idle close: 0 when no connection is left open, else the
// milliseconds until the open one has carried no request for idle_ms.
JNIEXPORT jlong JNICALL
Java_com_gesher_server_WindowsHost_nativeCloseIdleBrokeredClipboard(JNIEnv*, jclass, jlong idle_ms) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (g_pipe == INVALID_HANDLE_VALUE) return 0;
  const ULONGLONG idle = GetTickCount64() - g_used;
  if (idle_ms <= 0 || idle >= static_cast<ULONGLONG>(idle_ms)) {
    // The host sees its pipe break and ends; binderd's relay ends with it.
    CloseLocked();
    return 0;
  }
  return static_cast<jlong>(static_cast<ULONGLONG>(idle_ms) - idle);
}

}  // extern "C"
