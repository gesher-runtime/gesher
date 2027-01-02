/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's LE scans (#1026, docs/bluetooth.md). In the private
// system server's AppContainer Windows' BluetoothLEAdvertisementWatcher stops
// (Aborted) as it starts, so every app's scan failed there with
// HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_AVAILABLE); the desktop-user media host
// runs the watcher instead. A brokered_bluetooth_radio_wire.h connection whose
// request is kLeScan, and whose answer is S_OK, carries that watcher's reports
// from then on, in the frames below, until the system server closes it (which
// stops the watcher) or Windows stops the watcher.
//
// The system server keeps one such connection for each scanning mode (active,
// passive) and hands its reports to every scan of that mode that runs
// (Feed's taps), as each would have had from a watcher of its own; the
// connection closes kLingerMs after the last of them stops (a scan that starts
// meanwhile joins it, so that scans that cycle keep one host), and ends them all
// when Windows stops its watcher or the connection breaks. Each tap holds at
// most kQueueReports reports, the oldest dropped, as the backend's own scans.
// The reports reach the system server's BluetoothBroker, and from it the apps'
// processes, whose BluetoothLeScanner applies each scan's filters (the host and
// the system server filter nothing).
//
// Frames (brokered_bluetooth_radio_wire.h's Header: {magic, type, bytes}, then
// a big-endian payload), only from the host:
//   kReport   {address:u64, address_type:u8, rssi:i16, tx_power:i16, flags:u8 (1
//             connectable, 2 scan response, 4 legacy), the AD structures (0 to
//             kMaxAdvertisementBytes bytes)}
//   kStopped  {error:i32 (< 0)}: Windows stopped the watcher (its Stopped event's
//             BluetoothError, as the backend's scans report it); nothing follows
// The system server sends nothing after the request: the host ends the scan if it
// does, and the system server ends the connection on any frame that breaks a rule
// here. The host leaves out a report that breaks ValidReport (an advertisement's
// data past kMaxAdvertisementBytes, as BluetoothBroker does).
//
// This header has no Windows dependency: the host's relay (RelayReports, over a
// HostIo that brokered_bluetooth_radio.cc implements with the pipe) and the
// system server's Feed run in host tests (tools/test_bluetooth_radio_broker.py).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>

#include "bluetooth_queue.h"
#include "brokered_bluetooth_radio_wire.h"

namespace gesher::devices::bluetooth::radio_broker::le_scan {

enum FrameType : uint32_t {
  kReport = 32,
  kStopped = 33,
};

// An extended advertisement's data (BluetoothBroker's MAX_ADVERTISEMENT_BYTES).
inline constexpr uint32_t kMaxAdvertisementBytes = 1650;
inline constexpr uint32_t kReportHeaderBytes = 8 + 1 + 2 + 2 + 1;
inline constexpr uint32_t kMaxReportPayload = kReportHeaderBytes + kMaxAdvertisementBytes;
inline constexpr uint32_t kStoppedBytes = 4;
// A scan's reports not taken yet (the backend's own scans hold as many).
inline constexpr size_t kQueueReports = 2048;
// The host's wait for its watcher's next report, so that it still looks at the
// connection meanwhile; the frames it writes at once; and how long it waits for
// the system server to take them before it gives the scan up.
inline constexpr int kWaitMs = 50;
inline constexpr size_t kBatchBytes = 32 * 1024;
inline constexpr uint64_t kStallMs = 10000;
// How long the system server keeps a mode's connection (and its host's watcher)
// after its last scan stopped.
inline constexpr uint64_t kLingerMs = 5000;

inline constexpr uint8_t kConnectable = 1, kScanResponse = 2, kLegacy = 4;

// One advertising report (or scan response): bluetooth.h's Advertisement.
struct Report {
  uint64_t address = 0;
  uint8_t address_type = 0;  // 0 public, 1 random
  int16_t rssi = -127;
  int16_t tx_power = 127;    // 127: not present
  uint8_t flags = 0;         // kConnectable | kScanResponse | kLegacy
  std::vector<uint8_t> data;
};

inline bool ValidReport(const Report& r) {
  return r.address <= kMaxAddress && r.address_type <= 1 &&
         r.flags <= (kConnectable | kScanResponse | kLegacy) &&
         r.data.size() <= kMaxAdvertisementBytes;
}

inline void AppendHeader(std::vector<uint8_t>* out, uint32_t type, uint32_t bytes) {
  Header header{kMagic, type, bytes};
  uint8_t raw[sizeof(Header)];
  std::memcpy(raw, &header, sizeof(raw));
  out->insert(out->end(), std::begin(raw), std::end(raw));
}

// Appends r's frame: false (nothing appended) when it breaks ValidReport.
inline bool AppendReport(std::vector<uint8_t>* out, const Report& r) {
  if (!ValidReport(r)) return false;
  AppendHeader(out, kReport, static_cast<uint32_t>(kReportHeaderBytes + r.data.size()));
  PutBig32(out, static_cast<uint32_t>(r.address >> 32));
  PutBig32(out, static_cast<uint32_t>(r.address));
  PutU8(out, r.address_type);
  PutBig16(out, static_cast<uint16_t>(r.rssi));
  PutBig16(out, static_cast<uint16_t>(r.tx_power));
  PutU8(out, r.flags);
  out->insert(out->end(), r.data.begin(), r.data.end());
  return true;
}

// Appends the end of the scan: false (nothing appended) unless error is a failure.
inline bool AppendStopped(std::vector<uint8_t>* out, int32_t error) {
  if (error >= 0) return false;
  AppendHeader(out, kStopped, kStoppedBytes);
  PutBig32(out, static_cast<uint32_t>(error));
  return true;
}

inline bool DecodeReport(const uint8_t* p, size_t n, Report* out) {
  if (n < kReportHeaderBytes || n > kMaxReportPayload) return false;
  Reader reader(p, n);
  int32_t high = 0, low = 0;
  uint16_t rssi = 0, tx = 0;
  Report r;
  if (!reader.GetBig32(&high) || !reader.GetBig32(&low) || !reader.GetU8(&r.address_type) ||
      !reader.GetBig16(&rssi) || !reader.GetBig16(&tx) || !reader.GetU8(&r.flags))
    return false;
  r.address = (uint64_t{static_cast<uint32_t>(high)} << 32) | static_cast<uint32_t>(low);
  r.rssi = static_cast<int16_t>(rssi);
  r.tx_power = static_cast<int16_t>(tx);
  r.data.assign(p + kReportHeaderBytes, p + n);
  if (!ValidReport(r)) return false;
  *out = std::move(r);
  return true;
}

inline bool DecodeStopped(const uint8_t* p, size_t n, int32_t* error) {
  if (n != kStoppedBytes) return false;
  Reader reader(p, n);
  int32_t value = 0;
  if (!reader.GetBig32(&value) || value >= 0) return false;
  *error = value;
  return true;
}

// Splits the host's bytes into frames. False (the connection must end) for a
// header that is not this protocol's or a payload past kMaxReportPayload.
class FrameParser {
 public:
  template <typename F>
  bool Feed(const uint8_t* data, size_t size, F&& frame) {
    buffer_.insert(buffer_.end(), data, data + size);
    size_t used = 0;
    bool ok = true;
    while (buffer_.size() - used >= kHeaderBytes) {
      Header header;
      std::memcpy(&header, buffer_.data() + used, sizeof(header));
      if (header.magic != kMagic || header.bytes > kMaxReportPayload) {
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
  size_t Pending() const { return buffer_.size(); }

 private:
  std::vector<uint8_t> buffer_;
};

// --- the host ---------------------------------------------------------------------------

// The host's running watcher (bluetooth_win.cc's own scan, or a test's).
struct ReportSource {
  virtual ~ReportSource() = default;
  // The next report within timeoutMs (0: only one already there); false on
  // time-out or once the watcher stopped and its reports are taken.
  virtual bool Next(Report* out, int timeoutMs) = 0;
  // Why Windows stopped the watcher (< 0), 0 while it runs.
  virtual int32_t Error() = 0;
};

// The connection to the system server, as the host sees it.
struct HostIo {
  virtual ~HostIo() = default;
  // False once the system server closed its end, sent anything, or is no longer
  // live (binderd's answer): the scan ends.
  virtual bool Open() = 0;
  // Writes what the connection takes now of data (*moved, maybe 0): false once
  // it broke.
  virtual bool Write(const uint8_t* data, size_t size, size_t* moved) = 0;
  virtual uint64_t NowMs() = 0;
  virtual void Pause(int ms) = 0;
};

// Relays the watcher's reports until the system server closes the connection,
// it breaks, the system server takes nothing for kStallMs, or Windows stops the
// watcher (then kStopped is the last frame). The caller stops the watcher after.
inline void RelayReports(HostIo& io, ReportSource& scan) {
  std::vector<uint8_t> out;
  size_t sent = 0;
  uint64_t stalled_since = 0;
  bool stopped = false;
  for (;;) {
    if (!io.Open()) return;
    if (sent == out.size()) {
      if (stopped) return;  // kStopped is out
      out.clear();
      sent = 0;
      stalled_since = 0;
      Report r;
      if (scan.Next(&r, kWaitMs)) {
        AppendReport(&out, r);
        while (out.size() < kBatchBytes && scan.Next(&r, 0)) AppendReport(&out, r);
      } else if (const int32_t error = scan.Error(); error != 0) {
        AppendStopped(&out, error < 0 ? error : static_cast<int32_t>(0x80004005u));  // E_FAIL
        stopped = true;
      }
      continue;
    }
    size_t moved = 0;
    if (!io.Write(out.data() + sent, out.size() - sent, &moved)) return;
    sent += moved;
    if (moved != 0) {
      stalled_since = 0;
      continue;
    }
    const uint64_t now = io.NowMs();
    if (stalled_since == 0) {
      stalled_since = now == 0 ? 1 : now;
    } else if (now - stalled_since >= kStallMs) {
      return;
    }
    io.Pause(1);
  }
}

// --- the system server ------------------------------------------------------------------

// One connection's reports, shared by the scans of its mode. With a clock and
// linger_ms, the connection outlives its last scan by linger_ms (Done() then
// says so), and a scan that joins meanwhile takes it up again; without them the
// last scan's stop lets it go at once.
class Feed : public std::enable_shared_from_this<Feed> {
 public:
  explicit Feed(std::function<uint64_t()> now = nullptr, uint64_t linger_ms = 0)
      : now_(std::move(now)), linger_ms_(now_ ? linger_ms : 0) {}

  // One scan's view of the feed.
  class Tap {
   public:
    explicit Tap(std::shared_ptr<Feed> feed) : feed_(std::move(feed)) {}
    ~Tap() { Stop(); }
    Tap(const Tap&) = delete;
    Tap& operator=(const Tap&) = delete;

    // The next report within timeoutMs (< 0: no limit): false on time-out, or
    // once the scan has ended (Error() then says why) or stopped.
    bool Next(Report* out, int timeoutMs) { return queue_.Pop(out, timeoutMs); }
    // Why the scan ended (< 0), 0 while it runs and after Stop().
    int32_t Error() const { return error_.load(); }
    // Leaves the feed; the last tap to leave lets the connection go.
    void Stop() {
      if (stopped_.exchange(true)) return;
      feed_->Leave(this);
    }

   private:
    friend class Feed;
    const std::shared_ptr<Feed> feed_;
    Queue<Report> queue_{kQueueReports};
    std::atomic<int32_t> error_{0};
    std::atomic<bool> stopped_{false};
  };

  // A new tap for a scan, or null once the feed has ended or been let go (the
  // caller then opens a new connection).
  std::shared_ptr<Tap> Join() {
    std::lock_guard<std::mutex> lock(mu_);
    if (ended_ || released_) return nullptr;
    auto tap = std::make_shared<Tap>(shared_from_this());
    taps_.push_back(tap.get());
    idle_since_ = 0;
    return tap;
  }

  // One frame from the host: false (the connection must end) when it breaks a rule.
  bool OnFrame(uint32_t type, const uint8_t* p, size_t n) {
    if (type == kReport) {
      Report r;
      if (!DecodeReport(p, n, &r)) return false;
      std::lock_guard<std::mutex> lock(mu_);
      if (ended_) return false;
      for (Tap* tap : taps_) tap->queue_.Push(r);
      return true;
    }
    if (type == kStopped) {
      int32_t error = 0;
      if (!DecodeStopped(p, n, &error)) return false;
      std::lock_guard<std::mutex> lock(mu_);
      if (ended_) return false;
      EndLocked(error);
      return true;
    }
    return false;
  }

  // The connection ended (error < 0) without the host's kStopped: every scan
  // still running ends with that error.
  void End(int32_t error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!ended_) EndLocked(error < 0 ? error : static_cast<int32_t>(0x80004005u));  // E_FAIL
  }

  // Whether the connection has nothing left to carry: Windows stopped the
  // watcher, the connection ended, or the last scan left (linger_ms ago).
  bool Done() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!ended_ && !released_ && idle_since_ != 0 && now_() - idle_since_ >= linger_ms_)
      released_ = true;
    return ended_ || released_;
  }

  size_t taps() {
    std::lock_guard<std::mutex> lock(mu_);
    return taps_.size();
  }

 private:
  void Leave(Tap* tap) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = std::find(taps_.begin(), taps_.end(), tap);
    if (it != taps_.end()) taps_.erase(it);
    tap->queue_.Close();
    if (!taps_.empty() || ended_ || released_) return;
    if (linger_ms_ == 0) {
      released_ = true;
    } else {
      const uint64_t now = now_();
      idle_since_ = now == 0 ? 1 : now;
    }
  }

  void EndLocked(int32_t error) {
    ended_ = true;
    for (Tap* tap : taps_) {
      tap->error_.store(error);
      tap->queue_.Close();
    }
    taps_.clear();
  }

  const std::function<uint64_t()> now_;
  const uint64_t linger_ms_;
  std::mutex mu_;
  std::vector<Tap*> taps_;    // guarded by mu_
  bool ended_ = false;        // guarded by mu_
  bool released_ = false;     // guarded by mu_
  uint64_t idle_since_ = 0;   // guarded by mu_: when the last scan left (0: a scan runs)
};

}  // namespace gesher::devices::bluetooth::radio_broker::le_scan
