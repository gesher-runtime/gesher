/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's RFCOMM relay (compat/devices/brokered_bluetooth_rfcomm.h,
// #966) on the build host: the host's HostRelay over fake sockets, and the system
// server's ClientRelay, joined by an in-memory connection, as the media host's
// loop and the system server's reader thread join them on Windows. Checks the
// bytes both ways, each direction's window (a stream the app does not read, a
// remote that does not take its bytes), the end of a stream and its errors,
// Close and StopListening ending blocked calls, a listener's accepts, its
// limit, its failure, a broken connection, and each side's refusal of frames
// that break the protocol. Run by tools/test_bluetooth_radio_broker.py.
#include "brokered_bluetooth_rfcomm.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rb = gesher::devices::bluetooth::radio_broker;
namespace rf = gesher::devices::bluetooth::radio_broker::rfcomm;

namespace {

int checks = 0;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    std::exit(1);
  }
  ++checks;
}

void Pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Waits up to 5 s for `done`.
template <typename F>
bool Eventually(F done) {
  for (int i = 0; i < 500; ++i) {
    if (done()) return true;
    Pause(10);
  }
  return done();
}

// One remote device's end of a socket, and the host's socket buffer toward it.
struct Remote {
  std::vector<uint8_t> to_remote;    // what the host wrote, not yet taken by the remote
  std::vector<uint8_t> received;     // what the remote took
  std::vector<uint8_t> from_remote;  // what the remote sent, not yet read by the host
  size_t capacity = 1 << 20;         // the socket's send buffer
  bool eof = false;                  // the remote ended its stream
  int error = 0;                     // the socket failed
  bool closed = false;               // the host closed it
  size_t recv_calls = 0;
};

class FakeSockets final : public rf::HostSockets {
 public:
  std::mutex mu;
  std::map<uint32_t, Remote> remotes;
  std::vector<std::pair<uint64_t, Remote>> pending;  // connections waiting for accept
  int accept_error = 0;
  bool listening = false;
  bool stopped = false;

  int Accept(uint32_t stream, uint64_t* remote, int* error) override {
    std::lock_guard lock(mu);
    if (!listening) return 0;
    if (accept_error != 0) {
      *error = accept_error;
      return -1;
    }
    if (pending.empty()) return 0;
    *remote = pending.front().first;
    remotes[stream] = pending.front().second;
    pending.erase(pending.begin());
    return 1;
  }
  int Recv(uint32_t stream, uint8_t* buffer, int length) override {
    std::lock_guard lock(mu);
    Remote& r = remotes.at(stream);
    ++r.recv_calls;
    if (!r.from_remote.empty()) {
      const size_t n = r.from_remote.size() < static_cast<size_t>(length) ? r.from_remote.size()
                                                                          : static_cast<size_t>(length);
      std::copy(r.from_remote.begin(), r.from_remote.begin() + n, buffer);
      r.from_remote.erase(r.from_remote.begin(), r.from_remote.begin() + n);
      return static_cast<int>(n);
    }
    if (r.error != 0) return -r.error;
    if (r.eof) return 0;
    return -rf::kWouldBlock;
  }
  int Send(uint32_t stream, const uint8_t* buffer, int length) override {
    std::lock_guard lock(mu);
    Remote& r = remotes.at(stream);
    if (r.error != 0) return -r.error;
    if (r.to_remote.size() >= r.capacity) return -rf::kWouldBlock;
    const size_t room = r.capacity - r.to_remote.size();
    const size_t n = room < static_cast<size_t>(length) ? room : static_cast<size_t>(length);
    r.to_remote.insert(r.to_remote.end(), buffer, buffer + n);
    return static_cast<int>(n);
  }
  void Close(uint32_t stream) override {
    std::lock_guard lock(mu);
    remotes.at(stream).closed = true;
  }
  void StopListening() override {
    std::lock_guard lock(mu);
    listening = false;
    stopped = true;
  }
  void Wait(bool, const std::vector<uint32_t>&, const std::vector<uint32_t>&, int) override {
    Pause(1);
  }

  // The remote takes what the host wrote.
  void Drain(uint32_t stream) {
    std::lock_guard lock(mu);
    Remote& r = remotes[stream];
    r.received.insert(r.received.end(), r.to_remote.begin(), r.to_remote.end());
    r.to_remote.clear();
  }
  template <typename F>
  auto With(F f) {
    std::lock_guard lock(mu);
    return f(*this);
  }
};

// The connection: the host's loop on a thread of its own (as gesher-media-host's
// RelayRfcomm), the system server's reader on another (as RfcommConnection's),
// and the bytes between them in memory.
class Harness {
 public:
  explicit Harness(bool listener, FakeSockets& sockets)
      : sockets_(sockets),
        host_(sockets, listener),
        client_(listener, [this](const std::vector<uint8_t>& frame) {
          std::lock_guard lock(mu_);
          if (cut_) return false;
          to_host_.insert(to_host_.end(), frame.begin(), frame.end());
          ++frames_to_host_[Type(frame)];
          return true;
        }) {
    host_thread_ = std::thread([this] { HostLoop(); });
    reader_thread_ = std::thread([this] { ReaderLoop(); });
  }
  ~Harness() { Stop(); }

  void Stop() {
    stop_.store(true);
    if (host_thread_.joinable()) host_thread_.join();
    if (reader_thread_.joinable()) reader_thread_.join();
  }
  // The connection breaks (the host process ended).
  void Cut() {
    std::lock_guard lock(mu_);
    cut_ = true;
  }

  rf::ClientRelay& client() { return client_; }
  bool host_failed() const { return host_failed_.load(); }
  size_t max_client_buffered() const { return max_buffered_.load(); }
  int FramesToHost(uint32_t type) {
    std::lock_guard lock(mu_);
    return frames_to_host_[type];
  }
  // Runs f on the host's thread's state (between its steps).
  template <typename F>
  auto OnHost(F f) {
    std::lock_guard lock(host_mu_);
    return f(host_);
  }

 private:
  static uint32_t Type(const std::vector<uint8_t>& frame) {
    rb::Header h;
    std::memcpy(&h, frame.data(), sizeof(h));
    return h.op_or_status;
  }

  void HostLoop() {
    rf::FrameParser parser;
    while (!stop_.load()) {
      std::vector<uint8_t> in, out;
      {
        std::lock_guard lock(mu_);
        if (cut_) break;
        in.swap(to_host_);
      }
      std::lock_guard host_lock(host_mu_);
      if (!in.empty() &&
          !parser.Feed(in.data(), in.size(), [this](uint32_t t, const uint8_t* p, size_t n) {
            return host_.OnFrame(t, p, n);
          })) {
        host_failed_.store(true);
        std::lock_guard lock(mu_);
        cut_ = true;
        break;
      }
      host_.Pump(&out);
      if (!out.empty()) {
        std::lock_guard lock(mu_);
        if (cut_) break;
        to_client_.insert(to_client_.end(), out.begin(), out.end());
      } else {
        bool accept;
        std::vector<uint32_t> r, w;
        host_.Interest(&accept, &r, &w);
        sockets_.Wait(accept, r, w, 1);
      }
    }
  }

  void ReaderLoop() {
    rf::FrameParser parser;
    for (;;) {
      std::vector<uint8_t> in;
      bool cut;
      {
        std::lock_guard lock(mu_);
        in.swap(to_client_);
        cut = cut_;
      }
      if (!in.empty() &&
          !parser.Feed(in.data(), in.size(), [this](uint32_t t, const uint8_t* p, size_t n) {
            if (t == rf::kData) {
              // The relay holds at most a window per stream; a stream the test does not
              // read shows the bound.
              const size_t held = static_cast<size_t>(client_.Available(rf::Big32At(p))) + n - 4;
              if (held > max_buffered_.load()) max_buffered_.store(held);
            }
            return client_.OnFrame(t, p, n);
          })) {
        break;
      }
      if (in.empty() && (cut || stop_.load())) break;
      if (in.empty()) Pause(1);
    }
    client_.Broken();
  }

  FakeSockets& sockets_;
  std::mutex host_mu_;
  rf::HostRelay host_;
  rf::ClientRelay client_;
  std::mutex mu_;
  std::vector<uint8_t> to_host_, to_client_;
  std::map<uint32_t, int> frames_to_host_;
  bool cut_ = false;
  std::atomic<bool> stop_{false};
  std::atomic<bool> host_failed_{false};
  std::atomic<size_t> max_buffered_{0};
  std::thread host_thread_, reader_thread_;
};

std::vector<uint8_t> Pattern(size_t size, uint32_t seed) {
  std::vector<uint8_t> out(size);
  uint32_t x = seed;
  for (auto& b : out) {
    x = x * 1103515245u + 12345u;
    b = static_cast<uint8_t>(x >> 16);
  }
  return out;
}

// Reads until `size` bytes came, or the stream ended.
std::vector<uint8_t> ReadAll(rf::ClientRelay& relay, uint32_t id, size_t size, int* last = nullptr) {
  std::vector<uint8_t> got;
  std::vector<uint8_t> buffer(7000);
  while (got.size() < size) {
    const int n = relay.Read(id, buffer.data(), static_cast<int>(buffer.size()));
    if (last != nullptr) *last = n;
    if (n <= 0) break;
    got.insert(got.end(), buffer.begin(), buffer.begin() + n);
  }
  return got;
}

// --- frames, as each side receives them ----------------------------------------------------

std::vector<uint8_t> Frame(uint32_t type, uint32_t stream, std::vector<uint8_t> extra = {}) {
  std::vector<uint8_t> out;
  rf::AppendFrame(&out, type, stream, extra.data(), extra.size());
  return out;
}
std::vector<uint8_t> U32(uint32_t v) {
  std::vector<uint8_t> out;
  rb::PutBig32(&out, v);
  return out;
}
std::vector<uint8_t> U64(uint64_t v) {
  std::vector<uint8_t> out;
  rb::PutBig32(&out, static_cast<uint32_t>(v >> 32));
  rb::PutBig32(&out, static_cast<uint32_t>(v));
  return out;
}

// Feeds frames to one side: false at the first one it refuses.
template <typename Relay>
bool Feed(Relay& relay, const std::vector<std::vector<uint8_t>>& frames) {
  rf::FrameParser parser;
  for (const auto& f : frames) {
    if (!parser.Feed(f.data(), f.size(), [&](uint32_t t, const uint8_t* p, size_t n) {
          return relay.OnFrame(t, p, n);
        }))
      return false;
  }
  return parser.Pending() == 0;
}

void FrameChecks() {
  rf::FrameParser parser;
  int seen = 0;
  const auto count = [&](uint32_t, const uint8_t*, size_t) {
    ++seen;
    return true;
  };
  std::vector<uint8_t> two = Frame(rf::kCredit, 1, U32(5));
  const auto data = Frame(rf::kData, 2, std::vector<uint8_t>(100, 7));
  two.insert(two.end(), data.begin(), data.end());
  for (size_t i = 0; i < two.size(); ++i) Check(parser.Feed(&two[i], 1, count), "byte by byte");
  Check(seen == 2 && parser.Pending() == 0, "two frames from single bytes");
  std::vector<uint8_t> bad = Frame(rf::kData, 1, {1});
  bad[0] ^= 1;
  Check(!rf::FrameParser().Feed(bad.data(), bad.size(), count), "a header that is not ours");
  rb::Header big{rb::kMagic, rf::kData, rf::kMaxFramePayload + 1};
  Check(!rf::FrameParser().Feed(reinterpret_cast<uint8_t*>(&big), sizeof(big), count),
        "a payload past the limit, refused from its header");
  rb::Header tiny{rb::kMagic, rf::kClose, 3};
  Check(!rf::FrameParser().Feed(reinterpret_cast<uint8_t*>(&tiny), sizeof(tiny), count),
        "a payload without its stream");
  const auto max = Frame(rf::kData, 1, std::vector<uint8_t>(rf::kMaxFrameData, 1));
  seen = 0;
  Check(rf::FrameParser().Feed(max.data(), max.size(), count) && seen == 1, "the largest frame");
}

void ClientRefusals() {
  const auto send = [](const std::vector<uint8_t>&) { return true; };
  using Frames = std::vector<std::vector<uint8_t>>;
  const auto client = [&](const Frames& frames) {
    rf::ClientRelay relay(false, send);
    return Feed(relay, frames);
  };
  const auto listener = [&](const Frames& frames) {
    rf::ClientRelay relay(true, send);
    return Feed(relay, frames);
  };
  Check(client({Frame(rf::kData, 1, {1, 2}), Frame(rf::kCredit, 1, U32(0))}) == false,
        "client: a credit of 0");
  Check(client({Frame(rf::kData, 1, {1})}), "client: data of stream 1");
  Check(!client({Frame(rf::kData, 2, {1})}), "client: data of a stream never announced");
  Check(!client({Frame(rf::kData, 0, {1})}), "client: data of stream 0");
  Check(!client({Frame(rf::kData, 1)}), "client: empty data");
  Check(!client({Frame(rf::kCredit, 1, U32(1))}), "client: a credit for bytes never sent");
  Check(!client({Frame(rf::kAccepted, 2, U64(5))}), "client: an accept");
  Check(!client({Frame(rf::kClose, 1)}), "client: the host does not send kClose");
  Check(!client({Frame(99, 1)}), "client: an unknown frame");
  Check(!client({Frame(rf::kEnd, 1, U32(static_cast<uint32_t>(-1)))}), "client: a negative error");
  Check(!client({Frame(rf::kEnd, 0, U32(5))}), "client: no listener to end");
  Check(!client({Frame(rf::kEnd, 1, U32(0)), Frame(rf::kEnd, 1, U32(0))}), "client: two ends");
  Check(!client({Frame(rf::kEnd, 1, U32(0)), Frame(rf::kData, 1, {1})}), "client: data after the end");
  Check(!client({Frame(rf::kEnd, 1, {0, 0})}), "client: a short end");
  Frames full;
  for (uint32_t sent = 0; sent < rf::kWindow; sent += rf::kMaxFrameData)
    full.push_back(Frame(rf::kData, 1, std::vector<uint8_t>(rf::kMaxFrameData, 1)));
  Check(client(full), "client: a whole window");
  full.push_back(Frame(rf::kData, 1, {1}));
  Check(!client(full), "client: a byte past the window");
  Check(listener({Frame(rf::kAccepted, 1, U64(0x1122)), Frame(rf::kAccepted, 2, U64(0x3344))}),
        "listener: two accepts in order");
  Check(!listener({Frame(rf::kAccepted, 2, U64(0x1122))}), "listener: an accept out of order");
  Check(!listener({Frame(rf::kAccepted, 1, U64(0))}), "listener: address 0");
  Check(!listener({Frame(rf::kAccepted, 1, U64(rb::kMaxAddress + 1))}), "listener: an address past 48 bits");
  Check(!listener({Frame(rf::kAccepted, 1, U32(5))}), "listener: a short accept");
  Check(!listener({Frame(rf::kEnd, 0, U32(0))}), "listener: its end without an error");
  Check(!listener({Frame(rf::kEnd, 0, U32(10050)), Frame(rf::kAccepted, 1, U64(5))}),
        "listener: an accept after its end");
  Check(!listener({Frame(rf::kEnd, 0, U32(10050)), Frame(rf::kEnd, 0, U32(10050))}),
        "listener: two ends");
  Frames many;
  for (uint32_t i = 1; i <= rf::kMaxStreams; ++i) many.push_back(Frame(rf::kAccepted, i, U64(i)));
  Check(listener(many), "listener: kMaxStreams open");
  many.push_back(Frame(rf::kAccepted, rf::kMaxStreams + 1, U64(99)));
  Check(!listener(many), "listener: one past kMaxStreams open");
  many.pop_back();
  many.push_back(Frame(rf::kEnd, 3, U32(0)));
  many.push_back(Frame(rf::kAccepted, rf::kMaxStreams + 1, U64(99)));
  Check(listener(many), "listener: one more once one ended");
}

void HostRefusals() {
  FakeSockets sockets;
  using Frames = std::vector<std::vector<uint8_t>>;
  const auto client = [&](const Frames& frames) {
    rf::HostRelay relay(sockets, false);
    return Feed(relay, frames);
  };
  sockets.remotes[1];
  Check(client({Frame(rf::kData, 1, {1, 2, 3})}), "host: data of stream 1");
  Check(!client({Frame(rf::kData, 2, {1})}), "host: data of a stream never announced");
  Check(!client({Frame(rf::kData, 1)}), "host: empty data");
  Check(!client({Frame(rf::kCredit, 1, U32(1))}), "host: a credit for bytes never sent");
  Check(!client({Frame(rf::kClose, 0)}), "host: a client has no listener to close");
  Check(!client({Frame(rf::kClose, 2)}), "host: closing a stream never announced");
  Check(client({Frame(rf::kClose, 1), Frame(rf::kData, 1, {1}), Frame(rf::kCredit, 1, U32(4)),
                Frame(rf::kClose, 1)}),
        "host: frames for a stream closed here are dropped");
  Check(!client({Frame(rf::kAccepted, 1, U64(1))}), "host: the system server does not accept");
  Check(!client({Frame(rf::kEnd, 1, U32(0))}), "host: the system server does not end");
  Check(!client({Frame(rf::kClose, 1, {0})}), "host: a long close");
  Frames full;
  for (uint32_t sent = 0; sent < rf::kWindow; sent += rf::kMaxFrameData)
    full.push_back(Frame(rf::kData, 1, std::vector<uint8_t>(rf::kMaxFrameData, 1)));
  Check(client(full), "host: a whole window");
  full.push_back(Frame(rf::kData, 1, {1}));
  Check(!client(full), "host: a byte past the window");
  rf::HostRelay listener(sockets, true);
  Check(Feed(listener, {Frame(rf::kClose, 0), Frame(rf::kClose, 0)}),
        "host: a listener's close, twice");
  Check(!listener.listening(), "host: the listener stopped");
}

// --- a client socket -------------------------------------------------------------------

void ClientStream() {
  FakeSockets sockets;
  sockets.remotes[1];
  Harness h(false, sockets);
  auto& c = h.client();
  // The app's bytes reach the remote, in order, across many windows.
  const auto out = Pattern(1 << 20, 1);
  std::thread drain([&] {
    while (sockets.With([](FakeSockets& s) { return s.remotes[1].received.size(); }) < out.size()) {
      sockets.Drain(1);
      Pause(1);
    }
  });
  for (size_t done = 0; done < out.size();) {
    const int n = static_cast<int>(std::min<size_t>(70000, out.size() - done));
    Check(c.Write(1, out.data() + done, n) == n, "write returns its length");
    done += static_cast<size_t>(n);
  }
  drain.join();
  Check(sockets.With([&](FakeSockets& s) { return s.remotes[1].received == out; }),
        "1 MiB from the app reached the remote, in order");
  // The remote's bytes reach the app.
  const auto in = Pattern(1 << 20, 2);
  sockets.With([&](FakeSockets& s) {
    s.remotes[1].from_remote = in;
    return 0;
  });
  Check(ReadAll(c, 1, in.size()) == in, "1 MiB from the remote reached the app, in order");
  Check(h.max_client_buffered() <= rf::kWindow, "the system server never held more than a window");
  // The remote ends its stream: what came first is read, then the end.
  sockets.With([&](FakeSockets& s) {
    s.remotes[1].from_remote = {1, 2, 3};
    s.remotes[1].eof = true;
    return 0;
  });
  int last = 1;
  Check(ReadAll(c, 1, 100, &last) == std::vector<uint8_t>({1, 2, 3}) && last == 0,
        "the remote's last bytes, then the end of the stream");
  Check(c.Read(1, nullptr, 0) == 0, "a read of nothing");
  uint8_t byte = 0;
  Check(c.Read(1, &byte, 1) == 0, "the end again");
  Check(c.Write(1, &byte, 1) == -rf::kConnReset, "a write after the remote's end fails");
  Check(sockets.With([](FakeSockets& s) { return s.remotes[1].closed; }), "the host closed its socket");
  Check(!c.Idle(), "the app still holds the stream");
  c.Close(1);
  Check(c.Idle(), "closed: nothing left for the connection");
  Check(c.Read(1, &byte, 1) == 0 && c.Write(1, &byte, 1) == -rf::kNotConnected,
        "a closed stream reads its end and refuses writes");
  Check(!h.host_failed(), "the host took every frame");
}

void ClientWindows() {
  FakeSockets sockets;
  sockets.remotes[1].capacity = 1000;
  Harness h(false, sockets);
  auto& c = h.client();
  // The remote takes nothing: the app's write blocks once a window is out.
  std::atomic<int> written{-1};
  const auto out = Pattern(rf::kWindow * 3, 3);
  std::thread writer([&] { written.store(c.Write(1, out.data(), static_cast<int>(out.size()))); });
  Pause(200);
  Check(written.load() == -1, "a write past the window blocks");
  Check(h.OnHost([](rf::HostRelay& r) { return r.streams(); }) == 1, "the stream goes on");
  // The remote takes it all.
  std::thread drain([&] {
    while (sockets.With([](FakeSockets& s) { return s.remotes[1].received.size(); }) < out.size()) {
      sockets.Drain(1);
      Pause(1);
    }
  });
  writer.join();
  drain.join();
  Check(written.load() == static_cast<int>(out.size()), "then it finishes");
  Check(sockets.With([&](FakeSockets& s) { return s.remotes[1].received == out; }), "in order");
  // The app reads nothing: the host stops reading the socket at a window.
  sockets.With([&](FakeSockets& s) {
    s.remotes[1].from_remote = Pattern(rf::kWindow * 4, 4);
    return 0;
  });
  Check(Eventually([&] { return c.Available(1) == static_cast<int>(rf::kWindow); }),
        "a window reaches the system server");
  Pause(100);
  Check(c.Available(1) == static_cast<int>(rf::kWindow) &&
            sockets.With([](FakeSockets& s) { return s.remotes[1].from_remote.size(); }) ==
                rf::kWindow * 3,
        "and no more leaves the socket");
  bool accept = true;
  std::vector<uint32_t> read, write;
  h.OnHost([&](rf::HostRelay& r) {
    r.Interest(&accept, &read, &write);
    return 0;
  });
  Check(!accept && read.empty() && write.empty(), "the host waits on nothing of a full window");
  Check(ReadAll(c, 1, rf::kWindow * 4) == Pattern(rf::kWindow * 4, 4), "then the app reads it all");
  Check(h.max_client_buffered() <= rf::kWindow, "never more than a window held");
  // A socket error ends the stream with it.
  sockets.With([](FakeSockets& s) {
    s.remotes[1].error = rf::kConnReset;
    return 0;
  });
  uint8_t byte = 0;
  Check(c.Read(1, &byte, 1) == -rf::kConnReset, "the socket's error, as a read's");
  Check(c.Write(1, &byte, 1) == -rf::kConnReset, "and a write's");
}

void ClientClose() {
  FakeSockets sockets;
  sockets.remotes[1].capacity = 0;
  Harness h(false, sockets);
  auto& c = h.client();
  std::atomic<int> read{1}, wrote{1};
  const auto out = Pattern(rf::kWindow * 2, 5);
  std::thread reader([&] {
    uint8_t b[16];
    read.store(c.Read(1, b, sizeof(b)));
  });
  std::thread writer([&] { wrote.store(c.Write(1, out.data(), static_cast<int>(out.size()))); });
  Pause(200);
  Check(read.load() == 1 && wrote.load() == 1, "a read and a write block");
  c.Close(1);
  reader.join();
  writer.join();
  Check(read.load() == 0, "close ends the blocked read with the end of the stream");
  Check(wrote.load() == -rf::kNotConnected, "and the blocked write with WSAENOTCONN");
  Check(Eventually([&] { return sockets.With([](FakeSockets& s) { return s.remotes[1].closed; }); }),
        "the host closed its socket");
  Check(h.FramesToHost(rf::kClose) == 1, "one kClose");
  c.Close(1);
  Check(h.FramesToHost(rf::kClose) == 1, "closing twice sends nothing more");
  Check(!h.host_failed(), "the host took every frame");
}

void ClientBroken() {
  FakeSockets sockets;
  sockets.remotes[1].from_remote = {9, 8, 7};
  Harness h(false, sockets);
  auto& c = h.client();
  Check(Eventually([&] { return c.Available(1) == 3; }), "bytes arrive");
  h.Cut();
  Check(Eventually([&] { return c.broken(); }), "the connection broke");
  uint8_t buffer[8];
  Check(c.Read(1, buffer, sizeof(buffer)) == 3, "what came is still read");
  Check(c.Read(1, buffer, sizeof(buffer)) == -rf::kConnAborted, "then WSAECONNABORTED");
  Check(c.Write(1, buffer, 1) == -rf::kConnAborted, "a write too");
}

// --- a listener ---------------------------------------------------------------------------

void Listener() {
  FakeSockets sockets;
  sockets.listening = true;
  Harness h(true, sockets);
  auto& c = h.client();
  uint64_t remote = 0;
  int error = -1;
  Check(c.Accept(50, &remote, &error) == 0, "no connection: the accept's time passes");
  sockets.With([](FakeSockets& s) {
    for (uint64_t a : {0xA1ull, 0xA2ull, 0xA3ull}) s.pending.push_back({a, Remote{}});
    return 0;
  });
  Check(c.Accept(-1, &remote, &error) == 1 && remote == 0xA1, "the first connection");
  Check(c.Accept(1000, &remote, &error) == 2 && remote == 0xA2, "the second");
  // Streams are apart: each one's bytes are its own.
  sockets.With([](FakeSockets& s) {
    s.remotes[1].from_remote = {1, 1};
    s.remotes[2].from_remote = {2, 2, 2};
    return 0;
  });
  Check(ReadAll(c, 2, 3) == std::vector<uint8_t>({2, 2, 2}) &&
            ReadAll(c, 1, 2) == std::vector<uint8_t>({1, 1}),
        "each stream reads its own bytes");
  const std::vector<uint8_t> hello = {'h', 'i'};
  Check(c.Write(2, hello.data(), 2) == 2, "a write on the second");
  Check(Eventually([&] {
          sockets.Drain(2);
          return sockets.With([&](FakeSockets& s) { return s.remotes[2].received == hello; });
        }),
        "reaches its remote only");
  Check(sockets.With([](FakeSockets& s) { return s.remotes[1].to_remote.empty() && s.remotes[1].received.empty(); }),
        "not the first's");
  // The third waits, not taken, when the app closes the listener: it closes with it.
  Check(Eventually([&] { return sockets.With([](FakeSockets& s) { return s.remotes.count(3) == 1; }); }),
        "the third was accepted ahead");
  std::atomic<int64_t> blocked{99};
  c.StopListening();
  Check(c.Accept(-1, &remote, &error) == -1 && error == 0, "an accept after close: closed");
  Check(Eventually([&] {
          return sockets.With([](FakeSockets& s) { return s.stopped && s.remotes[3].closed; });
        }),
        "the host stopped listening and closed the connection not taken");
  Check(!sockets.With([](FakeSockets& s) { return s.remotes[1].closed || s.remotes[2].closed; }),
        "the taken ones go on");
  Check(c.Write(1, hello.data(), 2) == 2, "and still write");
  Check(!c.Idle(), "the app still holds two streams");
  c.Close(1);
  Check(!c.Idle(), "one");
  c.Close(2);
  Check(c.Idle(), "none: nothing left for the connection");
  Check(!h.host_failed(), "the host took every frame");
  (void)blocked;
}

void ListenerBlockedAccept() {
  FakeSockets sockets;
  sockets.listening = true;
  Harness h(true, sockets);
  auto& c = h.client();
  std::atomic<int64_t> got{99};
  std::atomic<int> error{-1};
  std::thread acceptor([&] {
    uint64_t remote = 0;
    int e = 0;
    got.store(c.Accept(-1, &remote, &e));
    error.store(e);
  });
  Pause(100);
  Check(got.load() == 99, "an accept without a limit blocks");
  c.StopListening();
  acceptor.join();
  Check(got.load() == -1 && error.load() == 0, "closing the listener ends it");
}

void ListenerLimit() {
  FakeSockets sockets;
  sockets.listening = true;
  sockets.With([](FakeSockets& s) {
    for (uint64_t a = 1; a <= rf::kMaxStreams + 3; ++a) s.pending.push_back({a, Remote{}});
    return 0;
  });
  Harness h(true, sockets);
  auto& c = h.client();
  Check(Eventually([&] { return sockets.With([](FakeSockets& s) { return s.pending.size(); }) == 3; }),
        "the host accepts kMaxStreams");
  Pause(100);
  Check(sockets.With([](FakeSockets& s) { return s.pending.size(); }) == 3, "and no more");
  uint64_t remote = 0;
  int error = 0;
  for (int64_t i = 1; i <= 2; ++i) Check(c.Accept(0, &remote, &error) == i, "taken");
  c.Close(1);
  Check(Eventually([&] { return sockets.With([](FakeSockets& s) { return s.pending.size(); }) == 2; }),
        "one more once one closed");
  // A remote's end frees a place too.
  sockets.With([](FakeSockets& s) {
    s.remotes[2].eof = true;
    return 0;
  });
  Check(Eventually([&] { return sockets.With([](FakeSockets& s) { return s.pending.size(); }) == 1; }),
        "and once one ended");
  Check(!h.host_failed(), "the host took every frame");
}

void ListenerFailure() {
  FakeSockets sockets;
  sockets.listening = true;
  sockets.pending.push_back({0xB1, Remote{}});
  Harness h(true, sockets);
  auto& c = h.client();
  Check(Eventually([&] { return sockets.With([](FakeSockets& s) { return s.remotes.count(1) == 1; }); }),
        "a connection accepted");
  sockets.With([](FakeSockets& s) {
    s.accept_error = 10050;  // WSAENETDOWN
    return 0;
  });
  uint64_t remote = 0;
  int error = 0;
  Check(Eventually([&] { return sockets.With([](FakeSockets& s) { return s.stopped; }); }),
        "the host stops a listener that failed");
  Check(c.Accept(0, &remote, &error) == 1 && remote == 0xB1, "what it accepted first is still taken");
  Check(c.Accept(-1, &remote, &error) == -1 && error == 10050, "then its error");
  c.StopListening();
  Check(h.FramesToHost(rf::kClose) == 0, "a listener the host ended is not closed again");
  c.Close(1);
  Check(c.Idle(), "nothing left");
}

void ListenerBroken() {
  FakeSockets sockets;
  sockets.listening = true;
  Harness h(true, sockets);
  auto& c = h.client();
  std::atomic<int64_t> got{99};
  std::atomic<int> error{-1};
  std::thread acceptor([&] {
    uint64_t remote = 0;
    int e = 0;
    got.store(c.Accept(-1, &remote, &e));
    error.store(e);
  });
  Pause(50);
  h.Cut();
  acceptor.join();
  Check(got.load() == -1 && error.load() == rf::kConnAborted, "a broken connection ends the accept");
}

}  // namespace

int main() {
  FrameChecks();
  ClientRefusals();
  HostRefusals();
  ClientStream();
  ClientWindows();
  ClientClose();
  ClientBroken();
  Listener();
  ListenerBlockedAccept();
  ListenerLimit();
  ListenerFailure();
  ListenerBroken();
  std::printf("bluetooth RFCOMM relay: %d checks passed\n", checks);
  return 0;
}
