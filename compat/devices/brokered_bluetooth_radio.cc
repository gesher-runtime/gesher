/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// brokered_bluetooth_radio.h's two ends. Built with
// GESHER_BLUETOOTH_RADIO_BROKER_HOST into gesher-media-host.exe (the host's
// loop), and without it into framework_runtime (the system server's client).
#include "brokered_bluetooth_radio.h"

#include <gesher/binder_bootstrap.h>

#include <algorithm>
#include <vector>

#ifndef GESHER_BLUETOOTH_RADIO_BROKER_HOST
#include <gesher/binder_endpoint.h>

#include <mutex>
#endif

namespace gesher::devices::bluetooth::radio_broker {

using gesher::binder_bootstrap::Transfer;

#ifdef GESHER_BLUETOOTH_RADIO_BROKER_HOST

namespace {

// PrivatePipe uses a 4096-byte buffer in PIPE_NOWAIT mode; the frames here are
// a few bytes, but stay in the same chunked form as the other brokers.
bool WriteChunked(HANDLE pipe, const void* data, size_t size, ULONGLONG deadline) {
  const auto* cursor = static_cast<const uint8_t*>(data);
  while (size != 0) {
    const DWORD chunk = static_cast<DWORD>(size < 2048 ? size : 2048);
    if (!Transfer(pipe, const_cast<uint8_t*>(cursor), chunk, true, deadline)) return false;
    cursor += chunk;
    size -= chunk;
  }
  return true;
}

// The desktop user's radio, read and switched, and its classic inquiry, with
// bluetooth_win.cc's own calls.
class WindowsRadio final : public Backend {
 public:
  State GetState() override { return ReadLocalRadio(); }
  Switch SetState(bool on) override { return SwitchLocalRadio(on); }
  Inquiry Inquire(int seconds) override { return InquireLocal(seconds); }
};

}  // namespace

void ServeBrokeredBluetoothRadio(HANDLE pipe, const std::function<bool()>& live) {
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) return;
  WindowsRadio backend;
  constexpr DWORD kIdlePauseMs = 32;
  constexpr ULONGLONG kIdleExitMs = 30000;
  DWORD pause = 1;
  ULONGLONG checked = GetTickCount64();
  ULONGLONG last_request = checked;
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) break;
    if (available < kHeaderBytes) {
      const ULONGLONG now = GetTickCount64();
      if (now - last_request >= kIdleExitMs) break;
      if (now - checked >= 1000) {
        if (!live()) break;
        checked = now;
      }
      Sleep(pause);
      pause = (std::min)(pause * 2, kIdlePauseMs);
      continue;
    }
    pause = 1;
    Header request{};
    if (!Transfer(pipe, &request, sizeof(request), false, GetTickCount64() + 5000) ||
        request.magic != kMagic || request.bytes > kMaxRequestPayload) break;
    std::vector<uint8_t> payload(request.bytes);
    if (request.bytes &&
        !Transfer(pipe, payload.data(), request.bytes, false, GetTickCount64() + 5000)) break;
    if (!live()) break;
    std::vector<uint8_t> reply;
    const int32_t status = Dispatch(backend, request.op_or_status, payload, &reply);
    checked = last_request = GetTickCount64();
    Header answer{kMagic, static_cast<uint32_t>(status), static_cast<uint32_t>(reply.size())};
    const ULONGLONG deadline = GetTickCount64() + 10000;
    if (!WriteChunked(pipe, &answer, sizeof(answer), deadline) ||
        (!reply.empty() && !WriteChunked(pipe, reply.data(), reply.size(), deadline))) break;
    if (status == kInvalid) break;
  }
}

#else  // the private system server's client

namespace {

std::mutex g_lock;
HANDLE g_pipe = INVALID_HANDLE_VALUE;  // guarded by g_lock

void ClosePipe() {
  if (g_pipe != INVALID_HANDLE_VALUE) {
    CloseHandle(g_pipe);
    g_pipe = INVALID_HANDLE_VALUE;
  }
}

bool PipeAlive(HANDLE pipe) {
  if (pipe == INVALID_HANDLE_VALUE) return false;
  DWORD available = 0;
  return PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) != FALSE;
}

// How one exchange over the connection ended.
enum class Exchange {
  kAnswered,   // a well-formed header and payload came back
  kBroken,     // a write or read failed before the deadline: the pipe is dead
  kTimedOut,   // the deadline passed: the host may still be working
  kMalformed,  // the host answered something that is not this protocol
  kCancelled,  // *cancel was set before the answer began: the host may still be working
};

// Waits until `bytes` can be read, the pipe breaks, the deadline passes or
// *cancel is set (checked every 20 ms).
Exchange WaitReadable(HANDLE pipe, DWORD bytes, ULONGLONG deadline,
                      const std::atomic<bool>* cancel) {
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) return Exchange::kBroken;
    if (available >= bytes) return Exchange::kAnswered;
    if (cancel != nullptr && cancel->load()) return Exchange::kCancelled;
    if (GetTickCount64() >= deadline) return Exchange::kTimedOut;
    Sleep(20);
  }
}

// WriteFile on a PIPE_NOWAIT byte pipe returns TRUE with nothing written while
// the buffer is full, and fails (ERROR_NO_DATA) once the other end is closing,
// so here every failed write means a dead connection.
bool WriteAll(HANDLE pipe, const void* data, size_t size, ULONGLONG deadline) {
  const auto* cursor = static_cast<const uint8_t*>(data);
  while (size != 0) {
    if (GetTickCount64() >= deadline) return false;
    const DWORD chunk = static_cast<DWORD>(size < 2048 ? size : 2048);
    DWORD moved = 0;
    if (!WriteFile(pipe, cursor, chunk, &moved, nullptr)) return false;
    if (moved == 0) {
      Sleep(1);
      continue;
    }
    cursor += moved;
    size -= moved;
  }
  return true;
}

Exchange SendAndReceive(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& request,
                        int32_t* status, std::vector<uint8_t>* reply, DWORD timeout_ms,
                        const std::atomic<bool>* cancel = nullptr) {
  Header header{kMagic, op, static_cast<uint32_t>(request.size())};
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  // Transfer gives up at once on a pipe error, and only at the deadline otherwise.
  const auto failed = [deadline] {
    return GetTickCount64() >= deadline ? Exchange::kTimedOut : Exchange::kBroken;
  };
  if (!WriteAll(pipe, &header, sizeof(header), deadline)) return failed();
  if (!request.empty() && !WriteAll(pipe, request.data(), request.size(), deadline)) return failed();
  if (cancel != nullptr) {
    const Exchange waited = WaitReadable(pipe, sizeof(Header), deadline, cancel);
    if (waited != Exchange::kAnswered) return waited;
  }
  Header answer{};
  if (!Transfer(pipe, &answer, sizeof(answer), false, deadline)) return failed();
  if (answer.magic != kMagic || answer.bytes > kMaxReplyPayload) return Exchange::kMalformed;
  reply->assign(answer.bytes, 0);
  if (answer.bytes && !Transfer(pipe, reply->data(), answer.bytes, false, deadline)) return failed();
  *status = static_cast<int32_t>(answer.op_or_status);
  return Exchange::kAnswered;
}

// One request over the kept connection, opened (again) when it is not alive.
// A query is sent again once, on a new connection, only when a kept connection
// turned out dead (the host ends after 30 s without a request and binderd then
// closes it); never after a timeout, a malformed answer or a failure on a
// connection just opened. A switch is never repeated.
bool Call(uint32_t op, const std::vector<uint8_t>& request, std::vector<uint8_t>* reply,
          DWORD timeout_ms, bool retry, HRESULT* failure) {
  std::lock_guard lock(g_lock);
  for (int attempt = 0;; ++attempt) {
    const bool kept = PipeAlive(g_pipe);
    if (!kept) {
      ClosePipe();
      g_pipe = gesher::binder_endpoint::OpenBluetoothRadioBroker();
      if (g_pipe == INVALID_HANDLE_VALUE) {
        *failure = HRESULT_FROM_WIN32(ERROR_PIPE_NOT_CONNECTED);
        return false;
      }
      DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
      SetNamedPipeHandleState(g_pipe, &mode, nullptr, nullptr);
    }
    int32_t status = kFailed;
    const Exchange exchange = SendAndReceive(g_pipe, op, request, &status, reply, timeout_ms);
    if (exchange == Exchange::kAnswered) {
      if (status == kOk) return true;
      // kInvalid: the host has closed the connection; kFailed: it kept it.
      if (status != kFailed) ClosePipe();
      *failure = E_UNEXPECTED;
      return false;
    }
    // A late answer must never be read as the next request's.
    ClosePipe();
    switch (exchange) {
      case Exchange::kTimedOut:
        *failure = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        return false;
      case Exchange::kMalformed:
        *failure = E_UNEXPECTED;
        return false;
      default:
        break;
    }
    if (!retry || !kept || attempt != 0) {
      *failure = HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
      return false;
    }
  }
}

}  // namespace

bool Brokered() { return gesher::binder_endpoint::UsesBrokeredBluetoothRadio(); }

bool FromSystemServer() { return gesher::binder_endpoint::ReadsBluetoothRadioFromSystemServer(); }

bool QueryState(State* out, HRESULT* failure) {
  std::vector<uint8_t> reply;
  // The host waits up to 10 s each for the adapter and its Radio object.
  if (!Call(kGetState, {}, &reply, 25000, true, failure)) return false;
  if (!DecodeState(reply, out)) {
    *failure = E_UNEXPECTED;
    return false;
  }
  return true;
}

namespace {

std::mutex g_inquiry_lock;
// A cancelled inquiry's connection, kept until its host answers, ends or
// passes its deadline (guarded by g_inquiry_lock).
HANDLE g_abandoned = INVALID_HANDLE_VALUE;
ULONGLONG g_abandoned_until = 0;

// Closes the cancelled inquiry's connection once its host has answered (a
// closed connection then ends that host), ended, or passed its deadline;
// false when *cancel is set first (the connection is still kept).
bool SettleAbandoned(const std::atomic<bool>* cancel) {
  while (g_abandoned != INVALID_HANDLE_VALUE) {
    DWORD available = 0;
    if (!PeekNamedPipe(g_abandoned, nullptr, 0, nullptr, &available, nullptr) || available != 0 ||
        GetTickCount64() >= g_abandoned_until) {
      CloseHandle(g_abandoned);
      g_abandoned = INVALID_HANDLE_VALUE;
      break;
    }
    if (cancel != nullptr && cancel->load()) return false;
    Sleep(20);
  }
  return true;
}

}  // namespace

bool RequestInquiry(int seconds, const std::atomic<bool>* cancel, Inquiry* out, HRESULT* failure) {
  std::lock_guard lock(g_inquiry_lock);
  *out = Inquiry{};
  if (!SettleAbandoned(cancel)) return true;
  const int bounded = (std::max)(1, (std::min)(seconds, static_cast<int>(kMaxInquirySeconds)));
  HANDLE pipe = gesher::binder_endpoint::OpenBluetoothRadioBroker();
  if (pipe == INVALID_HANDLE_VALUE) {
    *failure = HRESULT_FROM_WIN32(ERROR_PIPE_NOT_CONNECTED);
    return false;
  }
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  std::vector<uint8_t> request;
  PutU8(&request, static_cast<uint8_t>(bounded));
  std::vector<uint8_t> reply;
  int32_t status = kFailed;
  // Windows' inquiry (units of 1.28 s), then the host's start and its answer.
  const DWORD timeout_ms = static_cast<DWORD>(bounded) * 1300 + 20000;
  const ULONGLONG started = GetTickCount64();
  const Exchange exchange = SendAndReceive(pipe, kInquiry, request, &status, &reply, timeout_ms, cancel);
  if (exchange == Exchange::kCancelled) {
    // The host still runs Windows' inquiry: keep its connection until it
    // answers (or 10 s past the deadline, the host's own for writing).
    g_abandoned = pipe;
    g_abandoned_until = started + timeout_ms + 10000;
    return true;
  }
  CloseHandle(pipe);
  switch (exchange) {
    case Exchange::kAnswered:
      if (status == kOk && DecodeInquiry(reply, out)) return true;
      *out = Inquiry{};
      *failure = E_UNEXPECTED;
      return false;
    case Exchange::kTimedOut:
      *failure = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
      return false;
    case Exchange::kBroken:
      *failure = HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
      return false;
    default:
      *failure = E_UNEXPECTED;
      return false;
  }
}

bool RequestSwitch(bool on, Switch* out, HRESULT* failure) {
  std::vector<uint8_t> request;
  PutU8(&request, on ? 1 : 0);
  std::vector<uint8_t> reply;
  // RequestAccessAsync (10 s), the adapter and its radio (10 s each), SetStateAsync (15 s).
  if (!Call(kSetState, request, &reply, 50000, false, failure)) return false;
  if (!DecodeSwitch(reply, out)) {
    *failure = E_UNEXPECTED;
    return false;
  }
  return true;
}

#endif

}  // namespace gesher::devices::bluetooth::radio_broker
