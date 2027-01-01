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

#include <memory>
#include <mutex>
#include <thread>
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

// Whether the system server still holds its end of the connection.
bool PipeAlive(HANDLE pipe) {
  DWORD available = 0;
  return PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) != FALSE;
}

// Writes what the pipe takes now of out[*sent..]: false when the pipe broke.
bool WriteSome(HANDLE pipe, const std::vector<uint8_t>& out, size_t* sent) {
  while (*sent < out.size()) {
    const size_t left = out.size() - *sent;
    const DWORD chunk = static_cast<DWORD>(left < 2048 ? left : 2048);
    DWORD moved = 0;
    if (!WriteFile(pipe, out.data() + *sent, chunk, &moved, nullptr)) return false;
    if (moved == 0) return true;  // PIPE_NOWAIT: the buffer is full
    *sent += moved;
  }
  return true;
}

// Relays one RFCOMM socket's (or listener's) bytes (brokered_bluetooth_rfcomm.h)
// until the system server closes the connection or dies, breaks a rule, or
// takes nothing for 10 s. The system server's frames are read even while the
// host's own wait for room, so neither side's writes can wait on the other's.
// Then every stream drains (HostRelay::Detach): the app's bytes the host still
// holds are written, within kDrainMs, before its sockets close.
void RelayRfcomm(HANDLE pipe, rfcomm::HostSockets& sockets, bool listener,
                 const std::function<bool()>& live) {
  rfcomm::HostRelay relay(sockets, listener, [] { return static_cast<uint64_t>(GetTickCount64()); });
  rfcomm::FrameParser parser;
  std::vector<uint8_t> in(64 * 1024), out;
  // Reads up to `want` bytes of frames: 1 when some came, 0 none, -1 when the
  // read failed or a frame broke a rule.
  const auto take = [&](DWORD want) {
    DWORD got = 0;
    if (want > in.size()) want = static_cast<DWORD>(in.size());
    if (!ReadFile(pipe, in.data(), want, &got, nullptr)) return -1;
    if (got == 0) return 0;
    return parser.Feed(in.data(), got, [&relay](uint32_t type, const uint8_t* p, size_t n) {
             return relay.OnFrame(type, p, n);
           })
               ? 1
               : -1;
  };
  // Once the system server closed its end: what it wrote before (its last
  // data and closes) is still taken.
  const auto take_rest = [&] {
    while (take(static_cast<DWORD>(in.size())) > 0) {
    }
  };
  size_t sent = 0;
  ULONGLONG stalled_since = 0;  // when out last stopped moving (0: it moves)
  std::vector<uint32_t> read, write;
  bool accept = false;
  constexpr DWORD kIdlePauseMs = 16;
  DWORD pause = 1;
  ULONGLONG checked = GetTickCount64();
  for (;;) {
    bool moved = false;
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
      take_rest();
      break;
    }
    if (available != 0) {
      const int took = take(available);
      if (took < 0) break;
      moved = took > 0;
    }
    // New frames only once the last ones are out.
    if (sent == out.size()) {
      out.clear();
      sent = 0;
      moved = relay.Pump(&out) || moved;
    }
    const size_t before = sent;
    if (!WriteSome(pipe, out, &sent)) {
      take_rest();
      break;
    }
    const ULONGLONG now = GetTickCount64();
    if (sent != before || sent == out.size()) {
      stalled_since = 0;
      moved = moved || sent != before;
    } else if (stalled_since == 0) {
      stalled_since = now;
    } else if (now - stalled_since >= 10000) {
      break;
    }
    if (now - checked >= 1000) {
      if (!live()) break;
      checked = now;
    }
    if (moved) {
      pause = 1;
      continue;
    }
    if (sent != out.size()) {
      Sleep(1);  // waiting for room in the pipe
      continue;
    }
    relay.Interest(&accept, &read, &write);
    sockets.Wait(accept, read, write, static_cast<int>(pause));
    pause = (std::min)(pause * 2, kIdlePauseMs);
  }
  // Nothing more goes to the system server; each stream writes what it holds,
  // and HostRelay closes it at the latest kDrainMs on.
  relay.Detach();
  pause = 1;
  while (relay.streams() != 0) {
    out.clear();
    if (relay.Pump(&out)) {
      pause = 1;
      continue;
    }
    relay.Interest(&accept, &read, &write);
    sockets.Wait(accept, read, write, static_cast<int>(pause));
    pause = (std::min)(pause * 2, kIdlePauseMs);
  }
}

// A request's status and reply, written whole within 10 s: false when the
// connection closed first (the system server gave up).
bool WriteAnswer(HANDLE pipe, int32_t status, const std::vector<uint8_t>& reply) {
  Header header{kMagic, static_cast<uint32_t>(status), static_cast<uint32_t>(reply.size())};
  std::vector<uint8_t> out(reinterpret_cast<const uint8_t*>(&header),
                           reinterpret_cast<const uint8_t*>(&header) + sizeof(header));
  out.insert(out.end(), reply.begin(), reply.end());
  const ULONGLONG deadline = GetTickCount64() + 10000;
  for (size_t sent = 0; sent < out.size();) {
    const size_t before = sent;
    if (!WriteSome(pipe, out, &sent) || GetTickCount64() >= deadline) return false;
    if (sent == before) Sleep(1);
  }
  return true;
}

// kRfcommConnect or kRfcommListen: the socket (or listener), its answer, then
// its relay. A request that is not valid is answered kInvalid, and the
// connection ends.
void ServeRfcomm(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& payload,
                 const std::function<bool()>& live) {
  RfcommAnswer answer;
  std::unique_ptr<rfcomm::HostSockets> sockets;
  int32_t status = kOk;
  if (op == kRfcommConnect) {
    RfcommConnect request;
    if (!DecodeRfcommConnect(payload, &request)) {
      status = kInvalid;
    } else {
      ULONGLONG checked = GetTickCount64();
      sockets = ConnectLocalRfcomm(request, [&] {
        if (!PipeAlive(pipe)) return false;
        const ULONGLONG now = GetTickCount64();
        if (now - checked < 1000) return true;
        checked = now;
        return live();
      }, &answer);
    }
  } else {
    RfcommListen request;
    if (!DecodeRfcommListen(payload, &request)) {
      status = kInvalid;
    } else {
      sockets = ListenLocalRfcomm(request, &answer);
    }
  }
  std::vector<uint8_t> reply;
  if (status == kOk &&
      (!EncodeRfcommAnswer(answer, &reply) || (answer.hr == 0) != (sockets != nullptr))) {
    status = kFailed;
    reply.clear();
  }
  if (!WriteAnswer(pipe, status, reply)) return;
  if (status != kOk || answer.hr != 0 || !sockets || !live()) return;
  RelayRfcomm(pipe, *sockets, op == kRfcommListen, live);
}

// The connection, as the LE scan's relay sees it: open while the system server
// holds its end, sends nothing and is live (binderd's answer, asked once a second).
class PipeScanIo final : public le_scan::HostIo {
 public:
  PipeScanIo(HANDLE pipe, const std::function<bool()>& live)
      : pipe_(pipe), live_(live), checked_(GetTickCount64()) {}
  bool Open() override {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr) || available != 0)
      return false;
    const ULONGLONG now = GetTickCount64();
    if (now - checked_ >= 1000) {
      if (!live_()) return false;
      checked_ = now;
    }
    return true;
  }
  bool Write(const uint8_t* data, size_t size, size_t* moved) override {
    *moved = 0;
    const DWORD chunk = static_cast<DWORD>(size < 2048 ? size : 2048);
    DWORD wrote = 0;
    // PIPE_NOWAIT: TRUE with nothing written while the buffer is full.
    if (!WriteFile(pipe_, data, chunk, &wrote, nullptr)) return false;
    *moved = wrote;
    return true;
  }
  uint64_t NowMs() override { return GetTickCount64(); }
  void Pause(int ms) override { Sleep(static_cast<DWORD>(ms)); }

 private:
  const HANDLE pipe_;
  const std::function<bool()>& live_;
  ULONGLONG checked_;
};

// The host's watcher (bluetooth_win.cc's own scan), as the relay reads it.
class LocalReports final : public le_scan::ReportSource {
 public:
  explicit LocalReports(std::shared_ptr<Scan> scan) : scan_(std::move(scan)) {}
  bool Next(le_scan::Report* out, int timeoutMs) override {
    Advertisement a;
    if (!scan_->Next(&a, timeoutMs)) return false;
    *out = ReportOf(a);
    return true;
  }
  int32_t Error() override { return static_cast<int32_t>(scan_->Error()); }

 private:
  const std::shared_ptr<Scan> scan_;
};

// kLeScan (#1026): the watcher, its answer, then its reports until the system
// server closes the connection (or Windows stops the watcher). A request that
// is not valid is answered kInvalid, and the connection ends.
void ServeLeScan(HANDLE pipe, const std::vector<uint8_t>& payload,
                 const std::function<bool()>& live) {
  bool active = false;
  int32_t status = kOk;
  std::shared_ptr<Scan> scan;
  std::vector<uint8_t> reply;
  if (!DecodeLeScan(payload, &active)) {
    status = kInvalid;
  } else {
    HRESULT hr = S_OK;
    scan = ScanLocal(active, &hr);
    const int32_t answer = scan ? 0 : static_cast<int32_t>(FAILED(hr) ? hr : E_UNEXPECTED);
    if (!EncodeLeScanAnswer(answer, &reply)) status = kFailed;
  }
  if (WriteAnswer(pipe, status, reply) && status == kOk && scan && live()) {
    PipeScanIo io(pipe, live);
    LocalReports reports(scan);
    le_scan::RelayReports(io, reports);
  }
  if (scan) scan->Stop();
}

// kWaitChange (#1026): waits for a change this host hears Windows announce
// (WaitLocalChange) until the time-out, or until the system server's kWaitCancel,
// then answers. False (the connection ends) for a request that is not valid, a
// frame other than kWaitCancel meanwhile, a connection that broke or an answer
// not taken, or once binderd answers that the system server is no longer live.
bool ServeWaitChange(HANDLE pipe, const std::vector<uint8_t>& payload,
                     const std::function<bool()>& live) {
  uint32_t timeout_ms = 0;
  if (!DecodeWaitChange(payload, &timeout_ms)) {
    WriteAnswer(pipe, kInvalid, {});
    return false;
  }
  bool in_step = true;
  ULONGLONG checked = GetTickCount64();
  const bool changed = WaitLocalChange(static_cast<int>(timeout_ms), [&] {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
      in_step = false;
      return true;
    }
    if (available >= kHeaderBytes) {
      Header cancel{};
      if (!Transfer(pipe, &cancel, sizeof(cancel), false, GetTickCount64() + 5000) ||
          cancel.magic != kMagic || cancel.op_or_status != kWaitCancel || cancel.bytes != 0)
        in_step = false;
      return true;
    }
    const ULONGLONG now = GetTickCount64();
    if (now - checked >= 1000) {
      if (!live()) {
        in_step = false;
        return true;
      }
      checked = now;
    }
    return false;
  });
  if (!in_step) return false;
  std::vector<uint8_t> reply;
  EncodeWaitChangeAnswer(changed, &reply);
  return WriteAnswer(pipe, kOk, reply);
}

// The desktop user's radio, read and switched, its classic inquiry and its
// paired devices, with bluetooth_win.cc's own calls.
class WindowsRadio final : public Backend {
 public:
  State GetState() override { return ReadLocalRadio(); }
  Switch SetState(bool on) override { return SwitchLocalRadio(on); }
  Inquiry Inquire(int seconds) override { return InquireLocal(seconds); }
  BondedList Bonded() override { return ListBondedLocal(); }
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
    if (request.op_or_status == kRfcommConnect || request.op_or_status == kRfcommListen) {
      // The connection is this socket's from now on, and ends with it.
      ServeRfcomm(pipe, request.op_or_status, payload, live);
      break;
    }
    if (request.op_or_status == kLeScan) {
      // The connection is this scan's from now on, and ends with it.
      ServeLeScan(pipe, payload, live);
      break;
    }
    if (request.op_or_status == kWaitCancel) {
      // It crossed the answer of the wait it was to end: nothing to end, no answer.
      if (request.bytes != 0) break;
      continue;
    }
    if (request.op_or_status == kWaitChange) {
      if (!ServeWaitChange(pipe, payload, live)) break;
      checked = last_request = GetTickCount64();
      continue;
    }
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

// A connection kept for queries, with the lock its exchanges hold: the radio's
// (state and switch), and the paired devices' (#1026: listings of up to 60 s and
// waits for a change, which must never hold up a state query or a switch).
struct Kept {
  std::mutex lock;
  HANDLE pipe = INVALID_HANDLE_VALUE;  // guarded by lock
  std::atomic<int> wanted{0};          // RequestBonded calls waiting for lock
};
Kept g_radio, g_listing;

void ClosePipe(Kept& kept) {
  if (kept.pipe != INVALID_HANDLE_VALUE) {
    CloseHandle(kept.pipe);
    kept.pipe = INVALID_HANDLE_VALUE;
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
// cancel() turns true (checked every 20 ms).
Exchange WaitReadable(HANDLE pipe, DWORD bytes, ULONGLONG deadline,
                      const std::function<bool()>& cancel) {
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) return Exchange::kBroken;
    if (available >= bytes) return Exchange::kAnswered;
    if (cancel && cancel()) return Exchange::kCancelled;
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

// A cancel flag as WaitReadable's test (none for no flag).
std::function<bool()> Flag(const std::atomic<bool>* cancel) {
  if (cancel == nullptr) return nullptr;
  return [cancel] { return cancel->load(); };
}

// An answer's header and payload, read by the deadline; with cancel, the wait
// for its header ends (kCancelled, nothing read) when cancel() turns true.
Exchange Receive(HANDLE pipe, int32_t* status, std::vector<uint8_t>* reply, ULONGLONG deadline,
                 const std::function<bool()>& cancel = nullptr) {
  // Transfer gives up at once on a pipe error, and only at the deadline otherwise.
  const auto failed = [deadline] {
    return GetTickCount64() >= deadline ? Exchange::kTimedOut : Exchange::kBroken;
  };
  if (cancel) {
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

Exchange SendAndReceive(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& request,
                        int32_t* status, std::vector<uint8_t>* reply, DWORD timeout_ms,
                        const std::function<bool()>& cancel = nullptr) {
  Header header{kMagic, op, static_cast<uint32_t>(request.size())};
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  const auto failed = [deadline] {
    return GetTickCount64() >= deadline ? Exchange::kTimedOut : Exchange::kBroken;
  };
  if (!WriteAll(pipe, &header, sizeof(header), deadline)) return failed();
  if (!request.empty() && !WriteAll(pipe, request.data(), request.size(), deadline)) return failed();
  return Receive(pipe, status, reply, deadline, cancel);
}

// Opens `kept`'s connection (again) unless it is alive: false when no host
// could be asked. *reused: whether the connection was kept from before.
bool Connect(Kept& kept, bool* reused, HRESULT* failure) {
  *reused = PipeAlive(kept.pipe);
  if (*reused) return true;
  ClosePipe(kept);
  kept.pipe = gesher::binder_endpoint::OpenBluetoothRadioBroker();
  if (kept.pipe == INVALID_HANDLE_VALUE) {
    *failure = HRESULT_FROM_WIN32(ERROR_PIPE_NOT_CONNECTED);
    return false;
  }
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  SetNamedPipeHandleState(kept.pipe, &mode, nullptr, nullptr);
  return true;
}

// One request over `kept`'s connection, opened (again) when it is not alive.
// A query is sent again once, on a new connection, only when a kept connection
// turned out dead (the host ends after 30 s without a request and binderd then
// closes it); never after a timeout, a malformed answer or a failure on a
// connection just opened. A switch is never repeated. With `wanted`, the call
// counts itself there while it waits for the connection's lock (a change wait
// that holds it then ends).
bool Call(Kept& connection, uint32_t op, const std::vector<uint8_t>& request,
          std::vector<uint8_t>* reply, DWORD timeout_ms, bool retry, HRESULT* failure,
          bool wanted = false) {
  if (wanted) connection.wanted.fetch_add(1);
  std::unique_lock lock(connection.lock);
  if (wanted) connection.wanted.fetch_sub(1);
  for (int attempt = 0;; ++attempt) {
    bool kept = false;
    if (!Connect(connection, &kept, failure)) return false;
    int32_t status = kFailed;
    const Exchange exchange =
        SendAndReceive(connection.pipe, op, request, &status, reply, timeout_ms);
    if (exchange == Exchange::kAnswered) {
      if (status == kOk) return true;
      // kInvalid: the host has closed the connection; kFailed: it kept it.
      if (status != kFailed) ClosePipe(connection);
      *failure = E_UNEXPECTED;
      return false;
    }
    // A late answer must never be read as the next request's.
    ClosePipe(connection);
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
  if (!Call(g_radio, kGetState, {}, &reply, 25000, true, failure)) return false;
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
  const Exchange exchange =
      SendAndReceive(pipe, kInquiry, request, &status, &reply, timeout_ms, Flag(cancel));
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

bool RequestBonded(BondedList* out, HRESULT* failure) {
  std::vector<uint8_t> reply;
  // The host's two DeviceInformation listings (15 s each) and its look at each
  // device (10 s each); a paired device's lookup is usually at once.
  if (!Call(g_listing, kBonded, {}, &reply, 60000, true, failure, true)) return false;
  if (!DecodeBonded(reply, out)) {
    *failure = E_UNEXPECTED;
    return false;
  }
  return true;
}

bool RequestSwitch(bool on, Switch* out, HRESULT* failure) {
  std::vector<uint8_t> request;
  PutU8(&request, on ? 1 : 0);
  std::vector<uint8_t> reply;
  // RequestAccessAsync (10 s), the adapter and its radio (10 s each), SetStateAsync (15 s).
  if (!Call(g_radio, kSetState, request, &reply, 50000, false, failure)) return false;
  if (!DecodeSwitch(reply, out)) {
    *failure = E_UNEXPECTED;
    return false;
  }
  return true;
}

bool RequestChangeWait(int timeoutMs, const std::function<bool()>& cancel, bool* changed,
                       HRESULT* failure) {
  *changed = false;
  std::lock_guard lock(g_listing.lock);
  const auto stop = [&cancel] { return g_listing.wanted.load() > 0 || (cancel && cancel()); };
  if (stop()) return true;
  bool kept = false;
  if (!Connect(g_listing, &kept, failure)) return false;
  std::vector<uint8_t> request;
  EncodeWaitChange(static_cast<uint32_t>(timeoutMs < 0 ? 0 : timeoutMs), &request);
  uint32_t ms = 0;
  DecodeWaitChange(request, &ms);
  int32_t status = kFailed;
  std::vector<uint8_t> reply;
  // The host's wait, then its answer (written within 10 s).
  Exchange exchange = SendAndReceive(g_listing.pipe, kWaitChange, request, &status, &reply,
                                     static_cast<DWORD>(ms) + 10000, stop);
  if (exchange == Exchange::kCancelled) {
    // kWaitCancel ends the host's wait at once; the wait's answer still comes
    // (and a cancel that crosses it is dropped), so the connection stays in step.
    Header header{kMagic, kWaitCancel, 0};
    const ULONGLONG deadline = GetTickCount64() + 10000;
    exchange = WriteAll(g_listing.pipe, &header, sizeof(header), deadline)
                   ? Receive(g_listing.pipe, &status, &reply, deadline)
                   : Exchange::kBroken;
  }
  if (exchange == Exchange::kAnswered && status == kOk && DecodeWaitChangeAnswer(reply, changed))
    return true;
  // kInvalid closes the host's end; anything else leaves the connection out of step.
  if (exchange != Exchange::kAnswered || status != kFailed) ClosePipe(g_listing);
  *changed = false;
  *failure = exchange == Exchange::kTimedOut  ? HRESULT_FROM_WIN32(ERROR_TIMEOUT)
             : exchange == Exchange::kBroken ? HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE)
                                              : E_UNEXPECTED;
  return false;
}


// --- LE scans (#1026) -------------------------------------------------------------------------

namespace {

// One mode's scan connection (a host running a watcher): its reader thread
// hands the host's frames to the Feed, and closes the pipe (which stops the
// host's watcher and ends the host) once the feed is done: its last scan left
// kLingerMs before with none joining since, Windows stopped the watcher, the
// connection broke or a frame broke the protocol.
class ScanConnection : public std::enable_shared_from_this<ScanConnection> {
 public:
  // The feed keeps the connection le_scan::kLingerMs past its last scan's stop.
  explicit ScanConnection(HANDLE pipe)
      : pipe_(pipe),
        feed_(std::make_shared<le_scan::Feed>(
            [] { return static_cast<uint64_t>(GetTickCount64()); }, le_scan::kLingerMs)) {}
  ~ScanConnection() {
    if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
  }

  const std::shared_ptr<le_scan::Feed>& feed() const { return feed_; }

  void Start() {
    std::shared_ptr<ScanConnection> self = shared_from_this();
    std::thread([self] { self->ReadLoop(); }).detach();
  }

 private:
  void ReadLoop() {
    le_scan::FrameParser parser;
    std::vector<uint8_t> buffer(64 * 1024);
    int32_t error = static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE));
    DWORD pause = 1;
    while (!feed_->Done()) {
      DWORD available = 0;
      if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr)) break;
      if (available == 0) {
        Sleep(pause);
        pause = (std::min)(pause * 2, DWORD{16});
        continue;
      }
      pause = 1;
      DWORD got = 0;
      const DWORD want = available < buffer.size() ? available : static_cast<DWORD>(buffer.size());
      if (!ReadFile(pipe_, buffer.data(), want, &got, nullptr)) break;
      const auto frame = [this](uint32_t type, const uint8_t* p, size_t n) {
        return feed_->OnFrame(type, p, n);
      };
      if (got != 0 && !parser.Feed(buffer.data(), got, frame)) {
        error = static_cast<int32_t>(E_UNEXPECTED);
        break;
      }
    }
    // Nothing when Windows' kStopped ended the feed first, or no scan is left.
    feed_->End(error);
    CloseHandle(pipe_);
    pipe_ = INVALID_HANDLE_VALUE;
  }

  HANDLE pipe_;  // the reader's once it runs
  const std::shared_ptr<le_scan::Feed> feed_;
};

// A scan of the system server: its tap on its mode's connection.
class BrokeredScan final : public Scan {
 public:
  explicit BrokeredScan(std::shared_ptr<le_scan::Feed::Tap> tap) : tap_(std::move(tap)) {}
  ~BrokeredScan() override { Stop(); }
  bool Next(Advertisement* out, int timeoutMs) override {
    le_scan::Report r;
    if (!tap_->Next(&r, timeoutMs)) return false;
    *out = AdvertisementOf(r);
    return true;
  }
  HRESULT Error() override { return static_cast<HRESULT>(tap_->Error()); }
  void Stop() override { tap_->Stop(); }

 private:
  const std::shared_ptr<le_scan::Feed::Tap> tap_;
};

// The passive and the active mode's connection, each guarded by its mode's lock.
std::mutex g_scan_locks[2];
std::shared_ptr<ScanConnection> g_scan_connections[2];

}  // namespace

std::shared_ptr<Scan> StartLeScan(bool active, HRESULT* hr) {
  std::lock_guard lock(g_scan_locks[active ? 1 : 0]);
  std::shared_ptr<ScanConnection>& slot = g_scan_connections[active ? 1 : 0];
  if (slot) {
    if (std::shared_ptr<le_scan::Feed::Tap> tap = slot->feed()->Join()) {
      *hr = S_OK;
      return std::make_shared<BrokeredScan>(std::move(tap));
    }
    slot.reset();  // done: its reader closes it
  }
  HANDLE pipe = gesher::binder_endpoint::OpenBluetoothRadioBroker();
  if (pipe == INVALID_HANDLE_VALUE) {
    *hr = HRESULT_FROM_WIN32(ERROR_PIPE_NOT_CONNECTED);
    return nullptr;
  }
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  std::vector<uint8_t> request;
  EncodeLeScan(active, &request);
  int32_t status = kFailed, answer = 0;
  std::vector<uint8_t> reply;
  // The host's start and its watcher's (Start() answers at once).
  const Exchange exchange = SendAndReceive(pipe, kLeScan, request, &status, &reply, 20000);
  const bool valid = exchange == Exchange::kAnswered && status == kOk &&
                     DecodeLeScanAnswer(reply, &answer);
  if (!valid || answer < 0) {
    CloseHandle(pipe);
    if (valid) {
      *hr = static_cast<HRESULT>(answer);  // the host's watcher did not start
    } else if (exchange == Exchange::kTimedOut) {
      *hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    } else if (exchange == Exchange::kBroken) {
      *hr = HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
    } else {
      *hr = E_UNEXPECTED;
    }
    return nullptr;
  }
  auto connection = std::make_shared<ScanConnection>(pipe);
  std::shared_ptr<le_scan::Feed::Tap> tap = connection->feed()->Join();  // a new feed takes it
  connection->Start();
  slot = connection;
  *hr = S_OK;
  return std::make_shared<BrokeredScan>(std::move(tap));
}

// --- RFCOMM (#966) ----------------------------------------------------------------------------

namespace {

constexpr int kMaxRfcommConnections = 32;
std::atomic<int> g_rfcomm_connections{0};

// One RFCOMM connection's relay in this process: its reader thread hands the
// host's frames to the ClientRelay, and closes the pipe (which ends the host)
// once the connection is idle, broken or out of step.
class RfcommConnection : public std::enable_shared_from_this<RfcommConnection> {
 public:
  RfcommConnection(HANDLE pipe, bool listener)
      : pipe_(pipe),
        relay_(listener, [this](const std::vector<uint8_t>& frame) { return SendFrame(frame); }) {}
  ~RfcommConnection() {
    if (pipe_ != INVALID_HANDLE_VALUE) {
      CloseHandle(pipe_);
      g_rfcomm_connections.fetch_sub(1);
    }
  }

  rfcomm::ClientRelay& relay() { return relay_; }

  void Start() {
    std::shared_ptr<RfcommConnection> self = shared_from_this();
    std::thread([self] { self->ReadLoop(); }).detach();
  }

  // The app let go of the listener or of a stream: the connection ends once
  // nothing is left for it.
  void Released() {
    if (relay_.Idle()) stop_.store(true);
  }

 private:
  bool SendFrame(const std::vector<uint8_t>& frame) {
    std::lock_guard lock(write_lock_);
    if (pipe_ == INVALID_HANDLE_VALUE || stop_.load()) return false;
    if (WriteAll(pipe_, frame.data(), frame.size(), GetTickCount64() + 10000)) return true;
    // A frame cut off leaves the connection out of step.
    stop_.store(true);
    return false;
  }

  void ReadLoop() {
    rfcomm::FrameParser parser;
    std::vector<uint8_t> buffer(64 * 1024);
    DWORD pause = 1;
    while (!stop_.load()) {
      DWORD available = 0;
      if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr)) break;
      if (available == 0) {
        Sleep(pause);
        pause = (std::min)(pause * 2, DWORD{16});
        continue;
      }
      pause = 1;
      DWORD got = 0;
      const DWORD want = available < buffer.size() ? available : static_cast<DWORD>(buffer.size());
      if (!ReadFile(pipe_, buffer.data(), want, &got, nullptr)) break;
      const auto frame = [this](uint32_t type, const uint8_t* p, size_t n) {
        return relay_.OnFrame(type, p, n);
      };
      if (got != 0 && !parser.Feed(buffer.data(), got, frame)) break;
    }
    stop_.store(true);
    relay_.Broken();
    std::lock_guard lock(write_lock_);
    CloseHandle(pipe_);
    pipe_ = INVALID_HANDLE_VALUE;
    g_rfcomm_connections.fetch_sub(1);
  }

  std::mutex write_lock_;
  HANDLE pipe_;  // guarded by write_lock_ once the reader runs
  std::atomic<bool> stop_{false};
  rfcomm::ClientRelay relay_;
};

// Records a failure for the log (bluetooth.h's LastRfcommFailure) and answers it.
HRESULT RecordFailure(HRESULT hr, int step, long error, bool host, bool hresult = false) {
  SetRfcommFailure(gesher::devices::bluetooth::RfcommFailure{step, error, host, hresult});
  return hr;
}

// Opens a connection (a host), asks `op` and waits for its answer (cancel
// ends the wait): the connection, its relay running, when the host made the
// socket; else null and the failure.
std::shared_ptr<RfcommConnection> OpenRfcommConnection(uint32_t op,
                                                       const std::vector<uint8_t>& request,
                                                       DWORD timeout_ms,
                                                       const std::atomic<bool>* cancel,
                                                       RfcommAnswer* answer, HRESULT* failure) {
  const auto host_failed = [failure](HRESULT hr) {
    *failure = RecordFailure(hr, kStepHost, hr, false);
    return nullptr;
  };
  if (g_rfcomm_connections.fetch_add(1) >= kMaxRfcommConnections) {
    g_rfcomm_connections.fetch_sub(1);
    return host_failed(HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES));
  }
  HANDLE pipe = gesher::binder_endpoint::OpenBluetoothRadioBroker();
  if (pipe == INVALID_HANDLE_VALUE) {
    g_rfcomm_connections.fetch_sub(1);
    return host_failed(HRESULT_FROM_WIN32(ERROR_PIPE_NOT_CONNECTED));
  }
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  int32_t status = kFailed;
  std::vector<uint8_t> reply;
  const Exchange exchange =
      SendAndReceive(pipe, op, request, &status, &reply, timeout_ms, Flag(cancel));
  // A listener always has its channel.
  const bool valid = exchange == Exchange::kAnswered && status == kOk &&
                     DecodeRfcommAnswer(reply, answer) &&
                     (op != kRfcommListen || answer->hr != 0 || answer->channel != 0);
  if (!valid || answer->hr != 0) {
    CloseHandle(pipe);
    g_rfcomm_connections.fetch_sub(1);
    if (valid) {
      // Winsock's error for a Winsock call's failure, else (E_ABORT, E_NOTIMPL...) the HRESULT.
      const bool winsock = HRESULT_FACILITY(answer->hr) == FACILITY_WIN32;
      *failure = RecordFailure(answer->hr, answer->step,
                               winsock ? HRESULT_CODE(answer->hr) : answer->hr, true, !winsock);
      return nullptr;
    }
    switch (exchange) {
      case Exchange::kCancelled: *failure = E_ABORT; return nullptr;
      case Exchange::kTimedOut: return host_failed(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
      case Exchange::kBroken: return host_failed(HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE));
      default: return host_failed(E_UNEXPECTED);
    }
  }
  auto connection = std::make_shared<RfcommConnection>(pipe, op == kRfcommListen);
  connection->Start();
  return connection;
}

// A connected stream: a client's, or one a listener accepted.
class BrokeredStream final : public Socket {
 public:
  BrokeredStream(std::shared_ptr<RfcommConnection> connection, uint32_t id, uint64_t remote,
                 int channel)
      : connection_(std::move(connection)), id_(id), remote_(remote), channel_(channel) {}
  ~BrokeredStream() override { Close(); }
  HRESULT Connect() override { return closed_.load() ? E_ABORT : S_OK; }
  int Read(uint8_t* buffer, int length) override {
    return connection_->relay().Read(id_, buffer, length);
  }
  int Write(const uint8_t* buffer, int length) override {
    return connection_->relay().Write(id_, buffer, length);
  }
  int Available() override { return connection_->relay().Available(id_); }
  int Channel() override { return channel_; }
  uint64_t Remote() override { return remote_; }
  void Close() override {
    if (closed_.exchange(true)) return;
    connection_->relay().Close(id_);
    connection_->Released();
  }

 private:
  const std::shared_ptr<RfcommConnection> connection_;
  const uint32_t id_;
  const uint64_t remote_;
  const int channel_;
  std::atomic<bool> closed_{false};
};

// OpenRfcomm's socket: the host connects it on Connect().
class BrokeredClient final : public Socket {
 public:
  explicit BrokeredClient(const RfcommConnect& request) : request_(request) {}
  ~BrokeredClient() override { Close(); }

  HRESULT Connect() override {
    SetRfcommFailure(gesher::devices::bluetooth::RfcommFailure{});
    if (closed_.load()) return E_ABORT;
    if (Stream()) return S_OK;
    std::vector<uint8_t> request;
    EncodeRfcommConnect(request_, &request);
    RfcommAnswer answer;
    HRESULT failure = S_OK;
    // The host's connect gives up after 60 s.
    auto connection =
        OpenRfcommConnection(kRfcommConnect, request, 80000, &closed_, &answer, &failure);
    if (!connection) return closed_.load() ? E_ABORT : failure;
    auto stream = std::make_shared<BrokeredStream>(connection, 1, request_.address, answer.channel);
    {
      std::lock_guard lock(lock_);
      if (!closed_.load()) {
        stream_ = stream;
        channel_ = answer.channel;
        return S_OK;
      }
    }
    stream->Close();
    return E_ABORT;
  }
  int Read(uint8_t* buffer, int length) override {
    auto stream = Stream();
    return stream ? stream->Read(buffer, length) : (closed_.load() ? 0 : -rfcomm::kNotConnected);
  }
  int Write(const uint8_t* buffer, int length) override {
    auto stream = Stream();
    return stream ? stream->Write(buffer, length) : -rfcomm::kNotConnected;
  }
  int Available() override {
    auto stream = Stream();
    return stream ? stream->Available() : 0;
  }
  int Channel() override {
    std::lock_guard lock(lock_);
    return channel_;
  }
  uint64_t Remote() override { return request_.address; }
  void Close() override {
    closed_.store(true);
    std::shared_ptr<BrokeredStream> stream;
    {
      std::lock_guard lock(lock_);
      stream = stream_;
    }
    if (stream) stream->Close();
  }

 private:
  std::shared_ptr<BrokeredStream> Stream() {
    std::lock_guard lock(lock_);
    return stream_;
  }

  const RfcommConnect request_;
  std::atomic<bool> closed_{false};
  std::mutex lock_;
  std::shared_ptr<BrokeredStream> stream_;  // guarded by lock_
  int channel_ = 0;                         // guarded by lock_
};

class BrokeredListener final : public Server {
 public:
  BrokeredListener(std::shared_ptr<RfcommConnection> connection, int channel)
      : connection_(std::move(connection)), channel_(channel) {}
  ~BrokeredListener() override { Close(); }

  std::shared_ptr<Socket> Accept(int timeoutMs, HRESULT* hr) override {
    uint64_t remote = 0;
    int error = 0;
    const int64_t id = connection_->relay().Accept(timeoutMs, &remote, &error);
    if (id > 0) {
      *hr = S_OK;
      return std::make_shared<BrokeredStream>(connection_, static_cast<uint32_t>(id), remote,
                                              channel_);
    }
    *hr = id == 0       ? HRESULT_FROM_WIN32(WSAETIMEDOUT)
          : error == 0  ? E_ABORT
                        : HRESULT_FROM_WIN32(error);
    return nullptr;
  }
  int Channel() override { return channel_; }
  void Close() override {
    if (closed_.exchange(true)) return;
    connection_->relay().StopListening();
    connection_->Released();
  }

 private:
  const std::shared_ptr<RfcommConnection> connection_;
  const int channel_;
  std::atomic<bool> closed_{false};
};

}  // namespace

std::shared_ptr<Socket> OpenRfcomm(uint64_t address, const GUID& uuid, int channel, bool secure,
                                   HRESULT* hr) {
  RfcommConnect request;
  request.address = address;
  request.uuid = UuidOf(uuid);
  request.secure = secure;
  // As the Winsock backend's: a channel > 0 is the channel, else the SDP lookup of `uuid`.
  if (channel > static_cast<int>(kMaxRfcommChannel) || address == 0 || address > kMaxAddress) {
    *hr = E_INVALIDARG;
    return nullptr;
  }
  request.channel = static_cast<uint8_t>(channel > 0 ? channel : 0);
  *hr = S_OK;
  return std::make_shared<BrokeredClient>(request);
}

std::shared_ptr<Server> ListenRfcomm(const std::wstring& name, const GUID& uuid, bool secure,
                                     HRESULT* hr) {
  SetRfcommFailure(gesher::devices::bluetooth::RfcommFailure{});
  RfcommListen request;
  request.secure = secure;
  request.uuid = UuidOf(uuid);
  request.name = Utf8(name);
  std::vector<uint8_t> payload;
  if (!EncodeRfcommListen(request, &payload)) {
    *hr = E_INVALIDARG;
    return nullptr;
  }
  RfcommAnswer answer;
  auto connection = OpenRfcommConnection(kRfcommListen, payload, 20000, nullptr, &answer, hr);
  if (!connection) return nullptr;
  *hr = S_OK;
  return std::make_shared<BrokeredListener>(connection, answer.channel);
}

#endif

}  // namespace gesher::devices::bluetooth::radio_broker
