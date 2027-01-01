// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// The host half of tests/bluetooth/rfcomm_relay_windows_test.cc: the production
// host loop (brokered_bluetooth_radio.cc's ServeBrokeredBluetoothRadio and its
// RFCOMM relay) over scripted sockets in place of Winsock's, so that the relay
// runs over real Windows pipes on a PC (or under Wine) without a radio. Its
// standard input is the connection, as gesher-media-host.exe's is.
//   connect 0xE0: an echo (by UUID only when secure, the SPP UUID; else any channel)
//   connect 0xB0: kDownload bytes of a pattern, then the end of the stream
//   connect 0xEE: refused at connect, WSAEHOSTUNREACH
//   connect 0xC0: waits until the system server gives up, then E_ABORT
//   connect 0xD0 / 0xD1: a printer that takes its bytes slowly; the host's exit code tells
//                        whether it got kJob (0xD0) or 100 (0xD1) bytes of the pattern, all of
//                        them before its socket was shut down and closed (kSinkOk), or not
//                        (kSinkShort)
//   listen "relay test": channel 7, two connections (0xA1, 0xA2) that greet ("hello N") and echo
// and, for the paired devices and LE scans (#1026):
//   kBonded: two devices (0xA1 classic, connected; 0xB2 LE); kWaitChange: a wait of
//   kChangeAfterMs' length hears a change after 50 ms, any other waits for its end or
//   the system server's kWaitCancel; kLeScan: a watcher (active or passive) whose
//   reports, one every 10 ms, carry their count as the address, the active bit in
//   their flags' connectable bit, until the connection closes.
#include "../../compat/devices/brokered_bluetooth_radio.h"

#include <atomic>
#include <cstring>
#include <map>
#include <thread>
#include <string>
#include <vector>

namespace gesher::devices::bluetooth {
namespace rb = radio_broker;
namespace rf = radio_broker::rfcomm;

constexpr size_t kDownload = 300 * 1024;
constexpr size_t kJob = 200 * 1024;
constexpr int kSinkOk = 0x5A, kSinkShort = 0x5F;
int g_exit = 0;
constexpr int kHostUnreachable = 10065;  // WSAEHOSTUNREACH
constexpr rb::Uuid kSpp = {0x00, 0x00, 0x11, 0x01, 0x00, 0x00, 0x10, 0x00,
                           0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB};

rb::State ReadLocalRadio() {
  rb::State s;
  s.hr = E_NOTIMPL;
  return s;
}
rb::Switch SwitchLocalRadio(bool) {
  rb::Switch s;
  s.hr = E_NOTIMPL;
  return s;
}
rb::Inquiry InquireLocal(int) {
  rb::Inquiry i;
  i.hr = E_NOTIMPL;
  return i;
}
rb::BondedList ListBondedLocal() {
  rb::BondedList l;
  rb::Paired headset;
  headset.address = 0xA1;
  headset.kind = rb::kKindClassic;
  headset.connected = true;
  headset.name = "headset";
  headset.uuids = {kSpp};
  rb::Paired band;
  band.address = 0xB2;
  band.kind = rb::kKindLowEnergy;
  band.address_type = 1;
  band.name = "band";
  l.devices = {headset, band};
  return l;
}

constexpr int kChangeAfterMs = 777;

bool WaitLocalChange(int timeoutMs, const std::function<bool()>& stop) {
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    const ULONGLONG waited = GetTickCount64() - start;
    if (timeoutMs == kChangeAfterMs && waited >= 50) return true;
    if (waited >= static_cast<ULONGLONG>(timeoutMs) || stop()) return false;
    Sleep(10);
  }
}

namespace {

// A watcher's reports from a thread of its own, as Windows' come.
class ScriptedScan final : public Scan {
 public:
  explicit ScriptedScan(bool active) : active_(active) {
    thread_ = std::thread([this] {
      for (uint64_t n = 1; !stop_.load(); ++n) {
        Advertisement a;
        a.address = n;
        a.connectable = active_;
        a.data = {0x02, 0x01, 0x06};
        queue_.Push(a);
        Sleep(10);
      }
    });
  }
  ~ScriptedScan() override { Stop(); }
  bool Next(Advertisement* out, int timeoutMs) override { return queue_.Pop(out, timeoutMs); }
  HRESULT Error() override { return S_OK; }
  void Stop() override {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    queue_.Close();
  }

 private:
  const bool active_;
  Queue<Advertisement> queue_{2048};
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace

std::shared_ptr<Scan> ScanLocal(bool active, HRESULT* hr) {
  *hr = S_OK;
  return std::make_shared<ScriptedScan>(active);
}

namespace {

uint8_t PatternByte(size_t i) { return static_cast<uint8_t>((i * 7 + i / 251) & 0xFF); }

// A remote device: what it sends, and whether it echoes what it gets.
struct Scripted {
  std::vector<uint8_t> pending;  // to the host
  bool echo = false;
  bool eof = false;  // after pending
  size_t sink = 0;   // a printer: the bytes it expects
  std::vector<uint8_t> got;
  bool shut = false;
  unsigned calls = 0;
};

class ScriptedSockets final : public rf::HostSockets {
 public:
  std::map<uint32_t, Scripted> streams;
  std::vector<std::pair<uint64_t, Scripted>> incoming;
  bool listening = false;

  int Accept(uint32_t stream, uint64_t* remote, int*) override {
    if (!listening || incoming.empty()) return 0;
    *remote = incoming.front().first;
    streams[stream] = incoming.front().second;
    incoming.erase(incoming.begin());
    return 1;
  }
  int Recv(uint32_t stream, uint8_t* buffer, int length) override {
    auto it = streams.find(stream);
    if (it == streams.end()) return -10038;  // WSAENOTSOCK
    Scripted& s = it->second;
    if (s.pending.empty()) return s.eof ? 0 : -rf::kWouldBlock;
    const size_t n = s.pending.size() < static_cast<size_t>(length) ? s.pending.size()
                                                                    : static_cast<size_t>(length);
    std::memcpy(buffer, s.pending.data(), n);
    s.pending.erase(s.pending.begin(), s.pending.begin() + static_cast<std::ptrdiff_t>(n));
    return static_cast<int>(n);
  }
  int Send(uint32_t stream, const uint8_t* buffer, int length) override {
    auto it = streams.find(stream);
    if (it == streams.end()) return -10038;
    Scripted& s = it->second;
    if (s.sink != 0) {
      // Slow: every other call finds no room, the others take at most 2000 bytes.
      if (s.shut || ++s.calls % 2 == 0) return s.shut ? -10058 : -rf::kWouldBlock;  // WSAESHUTDOWN
      const int n = length < 2000 ? length : 2000;
      s.got.insert(s.got.end(), buffer, buffer + n);
      return n;
    }
    if (!s.echo) return length;
    // A small socket buffer: partial writes, and no room while the echo waits.
    if (s.pending.size() >= 32 * 1024) return -rf::kWouldBlock;
    const int n = length < 3000 ? length : 3000;
    s.pending.insert(s.pending.end(), buffer, buffer + n);
    return n;
  }
  void Shutdown(uint32_t stream) override {
    auto it = streams.find(stream);
    if (it != streams.end()) it->second.shut = true;
  }
  void Close(uint32_t stream) override {
    auto it = streams.find(stream);
    if (it == streams.end()) return;
    const Scripted& s = it->second;
    if (s.sink != 0) {
      bool same = s.shut && s.got.size() == s.sink;
      for (size_t i = 0; same && i < s.got.size(); ++i) same = s.got[i] == PatternByte(i);
      g_exit = same ? kSinkOk : kSinkShort;
    }
    streams.erase(it);
  }
  void StopListening() override { listening = false; }
  void Wait(bool, const std::vector<uint32_t>&, const std::vector<uint32_t>&, int timeout_ms) override {
    Sleep(static_cast<DWORD>(timeout_ms));
  }
};

}  // namespace

std::unique_ptr<rf::HostSockets> ConnectLocalRfcomm(const rb::RfcommConnect& request,
                                                    const std::function<bool()>& keep_going,
                                                    rb::RfcommAnswer* answer) {
  *answer = rb::RfcommAnswer{};
  const auto fail = [answer](HRESULT hr, uint8_t step) {
    answer->hr = hr;
    answer->step = step;
    return nullptr;
  };
  auto sockets = std::make_unique<ScriptedSockets>();
  Scripted remote;
  switch (request.address) {
    case 0xE0:
      if (request.channel == 0 && (!request.secure || request.uuid != kSpp))
        return fail(HRESULT_FROM_WIN32(10022), rb::kStepSecurity);  // not what the test sent
      remote.echo = true;
      break;
    case 0xB0:
      remote.pending.resize(kDownload);
      for (size_t i = 0; i < kDownload; ++i) remote.pending[i] = PatternByte(i);
      remote.eof = true;
      break;
    case 0xD0:
    case 0xD1:
      remote.sink = request.address == 0xD0 ? kJob : 100;
      break;
    case 0xEE:
      return fail(HRESULT_FROM_WIN32(kHostUnreachable), rb::kStepConnect);
    case 0xC0:
      while (keep_going()) Sleep(20);
      return fail(E_ABORT, rb::kStepConnect);
    default:
      return fail(HRESULT_FROM_WIN32(10047), rb::kStepSocket);
  }
  sockets->streams[1] = remote;
  answer->channel = request.channel != 0 ? request.channel : 5;
  return sockets;
}

std::unique_ptr<rf::HostSockets> ListenLocalRfcomm(const rb::RfcommListen& request,
                                                   rb::RfcommAnswer* answer) {
  *answer = rb::RfcommAnswer{};
  if (request.name != "relay test" || request.uuid != kSpp || request.secure) {
    answer->hr = HRESULT_FROM_WIN32(10022);
    answer->step = rb::kStepRegister;
    return nullptr;
  }
  auto sockets = std::make_unique<ScriptedSockets>();
  sockets->listening = true;
  for (int i = 1; i <= 2; ++i) {
    Scripted s;
    s.echo = true;
    const std::string hello = "hello " + std::to_string(i);
    s.pending.assign(hello.begin(), hello.end());
    sockets->incoming.push_back({0xA0u + i, s});
  }
  answer->channel = 7;
  return sockets;
}

}  // namespace gesher::devices::bluetooth

int wmain() {
  HANDLE data = GetStdHandle(STD_INPUT_HANDLE);
  if (GetFileType(data) != FILE_TYPE_PIPE) return ERROR_INVALID_HANDLE;
  gesher::devices::bluetooth::radio_broker::ServeBrokeredBluetoothRadio(data, [] { return true; });
  return gesher::devices::bluetooth::g_exit;
}
