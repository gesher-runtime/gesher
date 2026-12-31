/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's RFCOMM relay (#966, docs/bluetooth.md). Winsock
// refuses AF_BTH sockets in the private system server's AppContainer
// (WSAEACCES, even with the bluetooth capability), so the desktop-user media
// host makes them: a brokered_bluetooth_radio_wire.h connection whose request
// is kRfcommConnect or kRfcommListen, and whose answer is S_OK, carries that
// socket's bytes from then on, in the frames below, until the system server
// closes it.
//
// A connection relays streams: a client's connection the one it connected
// (stream 1), a listener's the connections it accepts (1, 2, 3...), each
// announced by kAccepted. Each direction of each stream has a window of
// kWindow bytes: a side sends a stream's data only while the other has not
// yet credited back kWindow of it, so neither side ever holds more than
// kWindow of a stream, and one stream an app does not read never stops the
// listener's others.
//
// Frames (brokered_bluetooth_radio_wire.h's Header: {magic, type, bytes}, then
// a big-endian payload that starts with the stream):
//   kData     both ways  {stream:u32, 1..kMaxFrameData bytes}
//   kCredit   both ways  {stream:u32, bytes:u32 (1..kWindow)}: that many sent bytes are taken
//   kEnd      host       {stream:u32, error:i32}: the stream ended, 0 at the remote's end of
//                        stream, else Winsock's error; nothing more of it follows. Stream 0:
//                        the listener failed (error > 0) and accepts no more
//   kAccepted host       {stream:u32, remote:u64}: the listener accepted a connection
//   kClose    server     {stream:u32}: the app closed the stream (0: the listener); the host
//                        sends nothing more of it, writes what it still holds of the app's
//                        bytes (at most kDrainMs), then shuts down and closes its socket
// Either side ends the connection on any frame that breaks a rule here; frames
// that arrive for a stream the receiver has already finished are dropped.
//
// This header has no Windows dependency: the host's side (HostRelay, over a
// HostSockets that bluetooth_win.cc implements with Winsock) and the system
// server's (ClientRelay) run in host tests (tools/test_bluetooth_radio_broker.py).
#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "brokered_bluetooth_radio_wire.h"

namespace gesher::devices::bluetooth::radio_broker::rfcomm {

enum FrameType : uint32_t {
  kData = 16,
  kCredit = 17,
  kEnd = 18,
  kAccepted = 19,
  kClose = 20,
};

inline constexpr uint32_t kMaxFrameData = 16 * 1024;
inline constexpr uint32_t kWindow = 64 * 1024;
// A listener's streams open at once (BluetoothBroker's MAX_SOCKETS_PER_APP):
// past it the host accepts no more until one ends or, closed, is flushed. The
// system server also holds at most this many accepted streams the app has not
// taken (ended ones too), and closes any one more at once.
inline constexpr uint32_t kMaxStreams = 32;
// How long the host goes on writing a closed stream's last bytes (the app's
// write then close, as an SPP printer's job) before it closes the socket anyway;
// the same bound holds for every stream once the connection itself ends.
inline constexpr uint64_t kDrainMs = 10000;
inline constexpr uint32_t kMaxFramePayload = 4 + kMaxFrameData;

// Winsock's errors used here (winerror.h's values, so that this header needs no Windows).
inline constexpr int kWouldBlock = 10035;      // WSAEWOULDBLOCK
inline constexpr int kConnAborted = 10053;     // WSAECONNABORTED: the relay itself ended
inline constexpr int kConnReset = 10054;       // WSAECONNRESET
inline constexpr int kNotConnected = 10057;    // WSAENOTCONN

inline void AppendFrame(std::vector<uint8_t>* out, uint32_t type, uint32_t stream,
                        const uint8_t* data = nullptr, size_t size = 0) {
  Header header{kMagic, type, static_cast<uint32_t>(4 + size)};
  uint8_t raw[sizeof(Header)];
  std::memcpy(raw, &header, sizeof(raw));
  out->insert(out->end(), std::begin(raw), std::end(raw));
  PutBig32(out, stream);
  if (size != 0) out->insert(out->end(), data, data + size);
}
inline void AppendU32Frame(std::vector<uint8_t>* out, uint32_t type, uint32_t stream,
                           uint32_t value) {
  uint8_t bytes[4] = {static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16),
                      static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
  AppendFrame(out, type, stream, bytes, 4);
}

inline uint32_t Big32At(const uint8_t* p) {
  return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
}

// Splits a byte stream into frames. False (the connection must end) for a
// header that is not this protocol's or a payload past kMaxFramePayload.
class FrameParser {
 public:
  // Takes bytes; calls frame(type, payload, size) for each complete frame,
  // stopping (false) when it answers false or a header is invalid.
  template <typename F>
  bool Feed(const uint8_t* data, size_t size, F&& frame) {
    buffer_.insert(buffer_.end(), data, data + size);
    size_t used = 0;
    bool ok = true;
    while (buffer_.size() - used >= kHeaderBytes) {
      Header header;
      std::memcpy(&header, buffer_.data() + used, sizeof(header));
      if (header.magic != kMagic || header.bytes < 4 || header.bytes > kMaxFramePayload) {
        ok = false;
        break;
      }
      if (buffer_.size() - used - kHeaderBytes < header.bytes) break;
      if (!frame(header.op_or_status, buffer_.data() + used + kHeaderBytes,
                 static_cast<size_t>(header.bytes))) {
        ok = false;
        break;
      }
      used += kHeaderBytes + header.bytes;
    }
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(used));
    return ok;
  }
  // Bytes held of a frame not complete yet.
  size_t Pending() const { return buffer_.size(); }

 private:
  std::vector<uint8_t> buffer_;
};

// --- the host ---------------------------------------------------------------------------

// The host's sockets, by stream (bluetooth_win.cc's Winsock ones, or a test's).
// All calls are non-blocking but Wait.
struct HostSockets {
  virtual ~HostSockets() = default;
  // The listener's next connection as `stream`: 1 accepted (*remote), 0 none yet,
  // -1 the listener failed (*error, a Winsock error).
  virtual int Accept(uint32_t stream, uint64_t* remote, int* error) = 0;
  // Bytes read (> 0), 0 at the end of the stream, or a negative Winsock error
  // (-kWouldBlock: nothing yet).
  virtual int Recv(uint32_t stream, uint8_t* buffer, int length) = 0;
  // Bytes written (> 0), or a negative Winsock error (-kWouldBlock: no room yet).
  virtual int Send(uint32_t stream, const uint8_t* buffer, int length) = 0;
  // Ends the stream's sending side once what was written is sent (shutdown(SD_SEND)).
  virtual void Shutdown(uint32_t stream) = 0;
  virtual void Close(uint32_t stream) = 0;
  // Closes the listener (and removes its SDP record); its accepted streams stay.
  virtual void StopListening() = 0;
  // Waits up to timeout_ms for one of these to be ready (Winsock's select).
  virtual void Wait(bool accept, const std::vector<uint32_t>& read,
                    const std::vector<uint32_t>& write, int timeout_ms) = 0;
};

inline uint64_t SteadyMs() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

// The host's half of one connection's relay: the system server's frames in
// (OnFrame), the sockets' bytes and the host's frames out (Pump). One thread.
//
// A stream the system server closed, and every stream once the connection
// ended (Detach), drains: the host sends no more frames of it and discards what
// its socket reads, but goes on writing the app's bytes it still holds, then
// shuts the socket down and closes it; one that has not drained within kDrainMs
// is closed as it is.
class HostRelay {
 public:
  // A client's connection starts with its connected socket as stream 1. `now`
  // gives milliseconds (a test's clock, or the steady clock).
  HostRelay(HostSockets& sockets, bool listener, std::function<uint64_t()> now = SteadyMs)
      : sockets_(sockets), listener_(listener), listening_(listener), now_(std::move(now)) {
    if (!listener) {
      streams_[1] = Stream{};
      last_ = 1;
    }
  }

  // One frame from the system server; false when it breaks a rule (the host
  // then ends the connection).
  bool OnFrame(uint32_t type, const uint8_t* p, size_t size) {
    if (size < 4) return false;
    const uint32_t id = Big32At(p);
    if (type == kClose) {
      if (size != 4) return false;
      if (id == 0) {
        if (!listener_) return false;
        StopListening();
        return true;
      }
      if (id > last_) return false;
      auto it = streams_.find(id);
      if (it != streams_.end() && !it->second.draining) Drain(it);
      return true;
    }
    if (id == 0 || id > last_) return false;
    auto it = streams_.find(id);
    // Ended or closed here already: dropped.
    if (it != streams_.end() && it->second.draining) it = streams_.end();
    if (type == kData) {
      const size_t bytes = size - 4;
      if (bytes == 0 || bytes > kMaxFrameData) return false;
      if (it == streams_.end()) return true;
      Stream& s = it->second;
      if (s.in_outstanding + bytes > kWindow) return false;
      s.in_outstanding += static_cast<uint32_t>(bytes);
      s.out.insert(s.out.end(), p + 4, p + size);
      return true;
    }
    if (type == kCredit) {
      if (size != 8) return false;
      const uint32_t bytes = Big32At(p + 4);
      if (bytes == 0 || bytes > kWindow) return false;
      if (it == streams_.end()) return true;
      if (bytes > it->second.sent_outstanding) return false;
      it->second.sent_outstanding -= bytes;
      return true;
    }
    return false;
  }

  // The connection ended (the system server closed it or died, or it broke the
  // protocol): the listener stops, and every stream drains. Pump then sends
  // nothing more; the caller pumps until streams() is 0.
  void Detach() {
    StopListening();
    for (auto it = streams_.begin(); it != streams_.end();) {
      auto next = std::next(it);
      if (!it->second.draining) Drain(it);
      it = next;
    }
  }

  // Accepts, reads and writes what the sockets allow and the windows permit,
  // appending the frames for the system server to *out. True when anything moved.
  bool Pump(std::vector<uint8_t>* out) {
    bool moved = listening_ && AcceptAll(out);
    uint8_t buffer[kMaxFrameData];
    for (auto it = streams_.begin(); it != streams_.end();) {
      const uint32_t id = it->first;
      Stream& s = it->second;
      if (s.draining) {
        bool done = false;
        moved = PumpDraining(id, s, buffer, &done) || moved;
        it = done ? streams_.erase(it) : std::next(it);
        continue;
      }
      int ended = -1;  // -1: the stream goes on; else kEnd's error
      // The app's bytes to the socket; each one taken is credited back.
      size_t taken = 0;
      while (taken < s.out.size()) {
        const size_t left = s.out.size() - taken;
        const int length = static_cast<int>((std::min)(left, size_t{kMaxFrameData}));
        const int n = sockets_.Send(id, s.out.data() + taken, length);
        if (n == -kWouldBlock) break;
        if (n <= 0 || n > length) {
          ended = n < 0 ? -n : kConnReset;
          break;
        }
        taken += static_cast<size_t>(n);
      }
      if (taken != 0) {
        s.out.erase(s.out.begin(), s.out.begin() + static_cast<std::ptrdiff_t>(taken));
        s.in_outstanding -= static_cast<uint32_t>(taken);
        if (ended < 0) AppendU32Frame(out, kCredit, id, static_cast<uint32_t>(taken));
        moved = true;
      }
      // The socket's bytes to the app, within the window.
      while (ended < 0 && s.sent_outstanding < kWindow) {
        const uint32_t room = kWindow - s.sent_outstanding;
        const int length = static_cast<int>(room < kMaxFrameData ? room : kMaxFrameData);
        const int n = sockets_.Recv(id, buffer, length);
        if (n == -kWouldBlock) break;
        if (n == 0) {
          ended = 0;
          break;
        }
        if (n < 0 || n > length) {
          ended = n < 0 ? -n : kConnReset;
          break;
        }
        s.sent_outstanding += static_cast<uint32_t>(n);
        AppendFrame(out, kData, id, buffer, static_cast<size_t>(n));
        moved = true;
      }
      if (ended >= 0) {
        AppendU32Frame(out, kEnd, id, static_cast<uint32_t>(ended));
        sockets_.Close(id);
        it = streams_.erase(it);
        moved = true;
      } else {
        ++it;
      }
    }
    return moved;
  }

  // What Wait should watch: the listener while it may accept, the streams with
  // room in their window (a draining one's until its remote ends), and those
  // with bytes to write.
  void Interest(bool* accept, std::vector<uint32_t>* read, std::vector<uint32_t>* write) const {
    *accept = listening_ && streams_.size() < kMaxStreams;
    read->clear();
    write->clear();
    for (const auto& [id, s] : streams_) {
      if (s.draining ? !s.remote_done : s.sent_outstanding < kWindow) read->push_back(id);
      if (!s.out.empty()) write->push_back(id);
    }
  }

  bool listening() const { return listening_; }
  // The streams whose sockets are open, draining ones included.
  size_t streams() const { return streams_.size(); }
  size_t draining() const {
    size_t n = 0;
    for (const auto& entry : streams_) n += entry.second.draining ? 1 : 0;
    return n;
  }

 private:
  struct Stream {
    std::vector<uint8_t> out;       // the app's bytes not yet written to the socket
    uint32_t in_outstanding = 0;    // received from the system server, not yet credited
    uint32_t sent_outstanding = 0;  // sent to the system server, not yet credited
    bool draining = false;          // closed by the system server, or the connection ended
    bool remote_done = false;       // draining: its socket read the end or an error
    uint64_t deadline = 0;          // draining: closed as it is from then on
  };

  // The stream drains: at once shut down and closed when nothing is left to write.
  void Drain(std::map<uint32_t, Stream>::iterator it) {
    Stream& s = it->second;
    s.draining = true;
    s.deadline = now_() + kDrainMs;
    if (s.out.empty()) {
      sockets_.Shutdown(it->first);
      sockets_.Close(it->first);
      streams_.erase(it);
    }
  }

  // A draining stream's step: what its socket takes of the app's bytes, its
  // reads discarded (a socket closed with unread bytes may be reset, losing
  // those not sent yet). *done once it is closed. True when anything moved.
  bool PumpDraining(uint32_t id, Stream& s, uint8_t* buffer, bool* done) {
    bool moved = false;
    size_t taken = 0;
    bool failed = false;
    while (taken < s.out.size()) {
      const size_t left = s.out.size() - taken;
      const int length = static_cast<int>((std::min)(left, size_t{kMaxFrameData}));
      const int n = sockets_.Send(id, s.out.data() + taken, length);
      if (n == -kWouldBlock) break;
      if (n <= 0 || n > length) {
        failed = true;
        break;
      }
      taken += static_cast<size_t>(n);
    }
    if (taken != 0) {
      s.out.erase(s.out.begin(), s.out.begin() + static_cast<std::ptrdiff_t>(taken));
      moved = true;
    }
    // A bounded read each step, so that a remote that keeps sending cannot hold the loop.
    for (int i = 0; !failed && !s.remote_done && i < 4; ++i) {
      const int n = sockets_.Recv(id, buffer, static_cast<int>(kMaxFrameData));
      if (n == -kWouldBlock) break;
      if (n <= 0 || n > static_cast<int>(kMaxFrameData)) {
        s.remote_done = true;
      }
      moved = true;
    }
    if (failed || s.out.empty() || now_() >= s.deadline) {
      if (!failed && s.out.empty()) sockets_.Shutdown(id);
      sockets_.Close(id);
      *done = true;
      moved = true;
    }
    return moved;
  }

  bool AcceptAll(std::vector<uint8_t>* out) {
    bool moved = false;
    while (listening_ && streams_.size() < kMaxStreams) {
      if (last_ == UINT32_MAX) {
        // No ids left: as a listener that failed.
        AppendU32Frame(out, kEnd, 0, static_cast<uint32_t>(kConnAborted));
        StopListening();
        return true;
      }
      uint64_t remote = 0;
      int error = 0;
      const int r = sockets_.Accept(last_ + 1, &remote, &error);
      if (r == 0) break;
      if (r < 0 || remote == 0 || remote > kMaxAddress) {
        if (r > 0) sockets_.Close(last_ + 1);
        AppendU32Frame(out, kEnd, 0,
                       static_cast<uint32_t>(r < 0 && error > 0 ? error : kConnAborted));
        StopListening();
        return true;
      }
      ++last_;
      streams_[last_] = Stream{};
      uint8_t address[8];
      for (int i = 0; i < 8; ++i) address[i] = static_cast<uint8_t>(remote >> (56 - 8 * i));
      AppendFrame(out, kAccepted, last_, address, sizeof(address));
      moved = true;
    }
    return moved;
  }

  void StopListening() {
    if (!listening_) return;
    listening_ = false;
    sockets_.StopListening();
  }

  HostSockets& sockets_;
  const bool listener_;
  bool listening_;
  const std::function<uint64_t()> now_;
  uint32_t last_ = 0;  // the last stream announced (a client's: 1)
  std::map<uint32_t, Stream> streams_;
};

// --- the system server ------------------------------------------------------------------

// The system server's half of one connection's relay. The connection's reader
// thread hands it the host's frames (OnFrame) and its end (Broken); the app's
// threads (BluetoothBroker's pumps) read, write, accept and close, each call
// blocking as a Winsock socket's would until Close or StopListening ends it.
// Frames go out through `send`, never under the lock, one whole frame at a time.
class ClientRelay {
 public:
  // Writes one whole frame to the host; false when the connection broke.
  using SendFrame = std::function<bool(const std::vector<uint8_t>& frame)>;

  // A client's relay starts with its connected stream 1, which the app holds.
  ClientRelay(bool listener, SendFrame send) : listener_(listener), send_(std::move(send)) {
    if (!listener) {
      Stream s;
      s.taken = true;
      streams_[1] = std::move(s);
      last_ = 1;
    }
  }

  // One frame from the host; false when it breaks a rule (the caller then ends
  // the connection and calls Broken).
  bool OnFrame(uint32_t type, const uint8_t* p, size_t size) {
    if (size < 4) return false;
    const uint32_t id = Big32At(p);
    uint32_t refuse = 0;  // an accepted stream the listener's app no longer takes
    {
      std::lock_guard lock(mu_);
      switch (type) {
        case kAccepted: {
          if (!listener_ || !host_listening_ || size != 12 || id != last_ + 1) return false;
          size_t open = 0;
          for (const auto& entry : streams_) open += entry.second.ended ? 0 : 1;
          if (open >= kMaxStreams) return false;
          const uint64_t remote = (uint64_t{Big32At(p + 4)} << 32) | Big32At(p + 8);
          if (remote == 0 || remote > kMaxAddress) return false;
          last_ = id;
          // The app has closed the listener, or has not taken kMaxStreams it
          // accepted (ended ones too, each holding up to a window): refused, and
          // the host closes it; its frames already on their way are dropped.
          if (stopped_ || broken_ || queue_.size() >= kMaxStreams) {
            refuse = broken_ ? 0 : id;
            break;
          }
          Stream s;
          s.remote = remote;
          streams_[id] = std::move(s);
          queue_.push_back(id);
          break;
        }
        case kData: {
          const size_t bytes = size - 4;
          if (id == 0 || id > last_ || bytes == 0 || bytes > kMaxFrameData) return false;
          auto it = streams_.find(id);
          if (it == streams_.end()) return true;  // closed here already: dropped
          Stream& s = it->second;
          if (s.ended || s.in_outstanding + bytes > kWindow) return false;
          s.in_outstanding += static_cast<uint32_t>(bytes);
          s.in.insert(s.in.end(), p + 4, p + size);
          break;
        }
        case kCredit: {
          if (id == 0 || id > last_ || size != 8) return false;
          const uint32_t bytes = Big32At(p + 4);
          if (bytes == 0 || bytes > kWindow) return false;
          auto it = streams_.find(id);
          if (it == streams_.end()) return true;
          Stream& s = it->second;
          if (s.ended || bytes > s.out_outstanding) return false;
          s.out_outstanding -= bytes;
          break;
        }
        case kEnd: {
          if (size != 8) return false;
          const auto error = static_cast<int32_t>(Big32At(p + 4));
          if (error < 0) return false;
          if (id == 0) {
            if (!listener_ || !host_listening_ || error == 0) return false;
            host_listening_ = false;
            listener_error_ = error;
            break;
          }
          if (id > last_) return false;
          auto it = streams_.find(id);
          if (it == streams_.end()) return true;
          if (it->second.ended) return false;
          it->second.ended = true;
          it->second.error = error;
          break;
        }
        default:
          return false;
      }
    }
    cv_.notify_all();
    if (refuse != 0) Send(kClose, refuse);
    return true;
  }

  // The connection ended: what was received stays readable, then every
  // stream not ended and the listener fail with kConnAborted.
  void Broken() {
    {
      std::lock_guard lock(mu_);
      broken_ = true;
    }
    cv_.notify_all();
  }

  // Bytes read (> 0), 0 at the end of the stream or once closed, or a negative
  // Winsock error.
  int Read(uint32_t id, uint8_t* buffer, int length) {
    if (length <= 0) return 0;
    std::unique_lock lock(mu_);
    Stream* s = nullptr;
    cv_.wait(lock, [&] {
      s = Find(id);
      return s == nullptr || !s->in.empty() || s->ended || broken_;
    });
    if (s == nullptr) return 0;
    if (s->in.empty()) {
      if (s->ended) return s->error != 0 ? -s->error : 0;
      return -kConnAborted;
    }
    const size_t n = (std::min)(s->in.size(), static_cast<size_t>(length));
    std::memcpy(buffer, s->in.data(), n);
    s->in.erase(s->in.begin(), s->in.begin() + static_cast<std::ptrdiff_t>(n));
    s->uncredited += static_cast<uint32_t>(n);
    // Credit in batches, and at once when nothing is left to read.
    uint32_t credit = 0;
    if (!s->ended && !broken_ && (s->uncredited >= kWindow / 4 || s->in.empty())) {
      credit = s->uncredited;
      s->in_outstanding -= credit;
      s->uncredited = 0;
    }
    lock.unlock();
    if (credit != 0) SendValue(kCredit, id, credit);
    return static_cast<int>(n);
  }

  // `length` once all is sent, or a negative Winsock error.
  int Write(uint32_t id, const uint8_t* data, int length) {
    int done = 0;
    while (done < length) {
      std::unique_lock lock(mu_);
      Stream* s = nullptr;
      cv_.wait(lock, [&] {
        s = Find(id);
        return s == nullptr || s->ended || broken_ || s->out_outstanding < kWindow;
      });
      if (s == nullptr) return -kNotConnected;
      if (s->ended) return -(s->error != 0 ? s->error : kConnReset);
      if (broken_) return -kConnAborted;
      uint32_t chunk = kWindow - s->out_outstanding;
      if (chunk > kMaxFrameData) chunk = kMaxFrameData;
      chunk = (std::min)(chunk, static_cast<uint32_t>(length - done));
      s->out_outstanding += chunk;
      lock.unlock();
      std::vector<uint8_t> frame;
      AppendFrame(&frame, kData, id, data + done, chunk);
      if (!send_(frame)) {
        Broken();
        return -kConnAborted;
      }
      done += static_cast<int>(chunk);
    }
    return done;
  }

  int Available(uint32_t id) {
    std::lock_guard lock(mu_);
    const Stream* s = Find(id);
    return s == nullptr ? 0 : static_cast<int>(s->in.size());
  }

  // The app closed the stream: its blocked calls end, and the host closes its socket.
  void Close(uint32_t id) {
    bool send = false;
    {
      std::lock_guard lock(mu_);
      auto it = streams_.find(id);
      if (it == streams_.end()) return;
      send = !it->second.ended && !broken_;
      streams_.erase(it);
    }
    cv_.notify_all();
    if (send) Send(kClose, id);
  }

  // The listener's next connection within timeout_ms (< 0: no limit): its
  // stream (> 0, *remote), 0 when the time passed, or -1 when the listener has
  // ended (*error: 0 when the app closed it, else Winsock's error).
  int64_t Accept(int timeout_ms, uint64_t* remote, int* error) {
    std::unique_lock lock(mu_);
    const auto ready = [&] { return !queue_.empty() || stopped_ || !host_listening_ || broken_; };
    if (timeout_ms < 0) {
      cv_.wait(lock, ready);
    } else if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready)) {
      return 0;
    }
    if (stopped_) {
      *error = 0;
      return -1;
    }
    if (!queue_.empty()) {
      const uint32_t id = queue_.front();
      queue_.pop_front();
      Stream& s = streams_[id];
      s.taken = true;
      *remote = s.remote;
      return id;
    }
    *error = host_listening_ ? kConnAborted : listener_error_;
    return -1;
  }

  // The app closed the listener: its connections the app has not taken close
  // with it; those it took go on.
  void StopListening() {
    std::vector<uint32_t> closed;
    bool send = false;
    {
      std::lock_guard lock(mu_);
      if (!listener_ || stopped_) return;
      stopped_ = true;
      send = host_listening_ && !broken_;
      for (uint32_t id : queue_) {
        if (!streams_[id].ended) closed.push_back(id);
        streams_.erase(id);
      }
      queue_.clear();
      if (broken_) closed.clear();
    }
    cv_.notify_all();
    if (send) Send(kClose, 0);
    for (uint32_t id : closed) Send(kClose, id);
  }

  // Nothing is left for the connection: the listener is closed (or there is
  // none) and the app has closed every stream.
  bool Idle() {
    std::lock_guard lock(mu_);
    return (!listener_ || stopped_) && streams_.empty();
  }

  bool broken() {
    std::lock_guard lock(mu_);
    return broken_;
  }

 private:
  struct Stream {
    std::vector<uint8_t> in;        // the host's bytes the app has not read
    uint32_t in_outstanding = 0;    // received, not yet credited back
    uint32_t uncredited = 0;        // read by the app, not yet credited back
    uint32_t out_outstanding = 0;   // sent, not yet credited by the host
    bool ended = false;             // the host's kEnd came
    int error = 0;                  // its error (0: the remote's end of stream)
    bool taken = false;             // the app holds it (a listener's: accepted)
    uint64_t remote = 0;
  };

  // A stream the app holds and has not closed.
  Stream* Find(uint32_t id) {
    auto it = streams_.find(id);
    return it == streams_.end() || !it->second.taken ? nullptr : &it->second;
  }

  void Send(uint32_t type, uint32_t id) {
    std::vector<uint8_t> frame;
    AppendFrame(&frame, type, id);
    if (!send_(frame)) Broken();
  }
  void SendValue(uint32_t type, uint32_t id, uint32_t value) {
    std::vector<uint8_t> frame;
    AppendU32Frame(&frame, type, id, value);
    if (!send_(frame)) Broken();
  }

  const bool listener_;
  const SendFrame send_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::map<uint32_t, Stream> streams_;  // the app's, and accepted ones not yet taken
  std::deque<uint32_t> queue_;          // accepted, not yet taken
  uint32_t last_ = 0;
  bool host_listening_ = true;          // a listener's until the host's kEnd for stream 0
  int listener_error_ = 0;
  bool stopped_ = false;                // the app closed the listener
  bool broken_ = false;
};

}  // namespace gesher::devices::bluetooth::radio_broker::rfcomm
