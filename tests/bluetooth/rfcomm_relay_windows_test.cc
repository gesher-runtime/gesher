// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// The installed device's RFCOMM relay (#966) over real Windows pipes: the
// system server's side (brokered_bluetooth_radio.cc built as the client:
// radio_broker::OpenRfcomm and ListenRfcomm, their sockets, listener and
// reader threads) against the production host loop over scripted sockets
// (rfcomm_relay_windows_host.cc, started for each connection as binderd starts
// gesher-media-host). No radio is needed: it runs on any Windows PC and under
// Wine. It checks a connect by UUID and by channel and their bytes both ways
// (an echo that takes its bytes slowly), a download to its end, a refused
// connect and its step, a connect that Close() ends, a listener's accepts,
// time-out and close, its connections outliving it, the limit of 32
// connections, that the bytes an app writes just before it closes reach the
// remote (a 200 KiB job, and 100 bytes whose data and close come in one read)
// before the host closes the socket, and that every host ends once its
// connection is closed. Then the paired devices' listing and the wait for a
// change on the listing's own kept connection (#1026): a change ends the wait, a
// listing or the caller's cancel ends it at once and the connection stays in
// step, the radio's state never waits behind it, and the host drops a kWaitCancel
// that crossed its answer and ends on any other frame during a wait; and LE
// scans' connections: one per mode, kept 5 s past the last stop for a scan that
// starts again, then closed.
//   rfcomm_relay_windows_test.exe <path to rfcomm_relay_windows_host.exe>
#include "../../compat/binder/launch_channel.h"
#include "../../compat/devices/brokered_bluetooth_radio.h"

#include <gesher/binder_endpoint.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bt = gesher::devices::bluetooth;
namespace rb = gesher::devices::bluetooth::radio_broker;
namespace rf = gesher::devices::bluetooth::radio_broker::rfcomm;
namespace launch = gesher::binder_launch;
using gesher::binder_peer::OwnedHandle;

namespace {

std::wstring g_host;
std::mutex g_hosts_lock;
std::vector<HANDLE> g_hosts;  // every host started, in order

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s (win32=%lu)\n", msg, GetLastError());
    std::exit(1);
  }
}

// The last host started ended within `ms`.
bool LastHostEnded(DWORD ms) {
  std::lock_guard lock(g_hosts_lock);
  return !g_hosts.empty() && WaitForSingleObject(g_hosts.back(), ms) == WAIT_OBJECT_0;
}
size_t Hosts() {
  std::lock_guard lock(g_hosts_lock);
  return g_hosts.size();
}
// The last host's exit code once it ended within `ms`, else STILL_ACTIVE.
DWORD LastHostExit(DWORD ms) {
  if (!LastHostEnded(ms)) return STILL_ACTIVE;
  std::lock_guard lock(g_hosts_lock);
  DWORD code = STILL_ACTIVE;
  GetExitCodeProcess(g_hosts.back(), &code);
  return code;
}

uint8_t PatternByte(size_t i) { return static_cast<uint8_t>((i * 7 + i / 251) & 0xFF); }

constexpr rb::Uuid kSpp = {0x00, 0x00, 0x11, 0x01, 0x00, 0x00, 0x10, 0x00,
                           0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB};

// Writes `out` on one thread while reading it back on this one.
bool Echo(bt::Socket& s, size_t size) {
  std::vector<uint8_t> out(size);
  for (size_t i = 0; i < size; ++i) out[i] = PatternByte(i * 3 + 1);
  std::atomic<int> wrote{0};
  std::thread writer([&] { wrote.store(s.Write(out.data(), static_cast<int>(out.size()))); });
  std::vector<uint8_t> back;
  std::vector<uint8_t> buffer(10000);
  while (back.size() < size) {
    const int n = s.Read(buffer.data(), static_cast<int>(buffer.size()));
    if (n <= 0) break;
    back.insert(back.end(), buffer.begin(), buffer.begin() + n);
  }
  writer.join();
  return wrote.load() == static_cast<int>(size) && back == out;
}

// A raw request on a connection of the test's own (PIPE_NOWAIT, as the client's).
bool RawSend(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& payload) {
  rb::Header header{rb::kMagic, op, static_cast<uint32_t>(payload.size())};
  std::vector<uint8_t> out(reinterpret_cast<const uint8_t*>(&header),
                           reinterpret_cast<const uint8_t*>(&header) + sizeof(header));
  out.insert(out.end(), payload.begin(), payload.end());
  size_t sent = 0;
  for (int i = 0; i < 1000 && sent < out.size(); ++i) {
    DWORD moved = 0;
    if (!WriteFile(pipe, out.data() + sent, static_cast<DWORD>(out.size() - sent), &moved, nullptr))
      return false;
    sent += moved;
    if (moved == 0) Sleep(5);
  }
  return sent == out.size();
}
// A raw answer within `ms`: false when none came whole.
bool RawAnswer(HANDLE pipe, int32_t* status, std::vector<uint8_t>* reply, DWORD ms) {
  std::vector<uint8_t> in;
  const ULONGLONG until = GetTickCount64() + ms;
  size_t want = sizeof(rb::Header);
  while (GetTickCount64() < until) {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) return false;
    if (available == 0) {
      Sleep(5);
      continue;
    }
    std::vector<uint8_t> chunk(available);
    DWORD got = 0;
    if (!ReadFile(pipe, chunk.data(), available, &got, nullptr)) return false;
    in.insert(in.end(), chunk.begin(), chunk.begin() + got);
    if (in.size() >= sizeof(rb::Header)) {
      rb::Header h;
      std::memcpy(&h, in.data(), sizeof(h));
      if (h.magic != rb::kMagic) return false;
      want = sizeof(h) + h.bytes;
      if (in.size() >= want) {
        *status = static_cast<int32_t>(h.op_or_status);
        reply->assign(in.begin() + sizeof(h), in.begin() + static_cast<std::ptrdiff_t>(want));
        return in.size() == want;
      }
    }
  }
  return false;
}

std::string ReadText(bt::Socket& s, size_t size) {
  std::string text;
  char buffer[64];
  while (text.size() < size) {
    const int n = s.Read(reinterpret_cast<uint8_t*>(buffer), static_cast<int>(size - text.size()));
    if (n <= 0) break;
    text.append(buffer, static_cast<size_t>(n));
  }
  return text;
}

}  // namespace

// The system server's way to binderd, here a new host per connection.
namespace gesher::binder_endpoint {
bool UsesBrokeredBluetoothRadio() { return true; }
bool ReadsBluetoothRadioFromSystemServer() { return false; }
HANDLE OpenBluetoothRadioBroker() {
  OwnedHandle data, child;
  if (!launch::PrivatePipe(&data, &child)) return INVALID_HANDLE_VALUE;
  OwnedHandle null(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, 0, nullptr));
  HANDLE inherited[] = {child.get(), null.get()};
  for (HANDLE h : inherited)
    if (!SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) return INVALID_HANDLE_VALUE;
  SIZE_T bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
  std::vector<BYTE> storage(bytes);
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  if (!InitializeProcThreadAttributeList(attrs, 1, 0, &bytes) ||
      !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                 sizeof(inherited), nullptr, nullptr))
    return INVALID_HANDLE_VALUE;
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = child.get();
  si.StartupInfo.hStdOutput = null.get();
  si.StartupInfo.hStdError = null.get();
  si.lpAttributeList = attrs;
  std::wstring cmd = L"\"" + g_host + L"\"";
  PROCESS_INFORMATION pi{};
  const BOOL started = CreateProcessW(g_host.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                      CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                                      nullptr, &si.StartupInfo, &pi);
  DeleteProcThreadAttributeList(attrs);
  if (!started) return INVALID_HANDLE_VALUE;
  CloseHandle(pi.hThread);
  {
    std::lock_guard lock(g_hosts_lock);
    g_hosts.push_back(pi.hProcess);
  }
  return data.release();
}
}  // namespace gesher::binder_endpoint

// What bluetooth.cc and bluetooth_win.cc give the client in framework_runtime.
namespace gesher::devices::bluetooth {
namespace {
thread_local RfcommFailure t_failure;
}
RfcommFailure LastRfcommFailure() { return t_failure; }
void SetRfcommFailure(const RfcommFailure& failure) { t_failure = failure; }
std::string Utf8(const std::wstring& s) {
  if (s.empty()) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr,
                      nullptr);
  return out;
}
}  // namespace gesher::devices::bluetooth

int wmain(int argc, wchar_t** argv) {
  Check(argc == 2, "expected the path of rfcomm_relay_windows_host.exe");
  g_host = argv[1];
  const GUID spp = rb::GuidOf(kSpp);
  Check(rb::UuidOf(spp) == kSpp, "a UUID round-trips through GUID");
  HRESULT hr = E_FAIL;

  // A connect by UUID, secure: the bytes go there and back.
  {
    auto s = rb::OpenRfcomm(0xE0, spp, 0, true, &hr);
    Check(s && hr == S_OK && Hosts() == 0, "open asks no host yet");
    uint8_t byte = 0;
    Check(s->Read(&byte, 1) == -rf::kNotConnected && s->Write(&byte, 1) == -rf::kNotConnected,
          "not connected yet");
    Check(s->Connect() == S_OK && s->Channel() == 5 && s->Remote() == 0xE0, "connected by UUID");
    Check(s->Connect() == S_OK && Hosts() == 1, "connect again: the same connection");
    Check(Echo(*s, 256 * 1024), "256 KiB there and back through a slow echo");
    s->Close();
    Check(LastHostEnded(5000), "its host ends once the socket closes");
    Check(s->Read(&byte, 1) == 0 && s->Write(&byte, 1) == -rf::kNotConnected, "closed");
  }
  // By channel, insecure.
  {
    auto s = rb::OpenRfcomm(0xE0, GUID{}, 3, false, &hr);
    Check(s && s->Connect() == S_OK && s->Channel() == 3, "connected to channel 3");
    Check(Echo(*s, 1000), "bytes there and back");
    s.reset();
    Check(LastHostEnded(5000), "its host ends once the socket is released");
  }
  // A download to its end.
  {
    auto s = rb::OpenRfcomm(0xB0, spp, 0, true, &hr);
    Check(s && s->Connect() == S_OK, "connected");
    std::vector<uint8_t> got, buffer(5000);
    int n = 0;
    while ((n = s->Read(buffer.data(), static_cast<int>(buffer.size()))) > 0)
      got.insert(got.end(), buffer.begin(), buffer.begin() + n);
    bool same = got.size() == 300 * 1024;
    for (size_t i = 0; same && i < got.size(); ++i) same = got[i] == PatternByte(i);
    Check(n == 0 && same, "300 KiB, in order, then the end of the stream");
    Check(s->Read(buffer.data(), 1) == 0, "the end again");
    Check(s->Write(buffer.data(), 1) == -rf::kConnReset, "a write after the remote's end");
    s->Close();
    Check(LastHostEnded(5000), "its host ends");
  }
  // A printer's job: written, then closed at once. The host writes what it still
  // holds (up to a window, through a slow socket) before it shuts the socket down
  // and closes it, though the system server closed the connection right away.
  for (const uint64_t printer : {0xD0ull, 0xD1ull}) {
    auto s = rb::OpenRfcomm(printer, spp, 0, true, &hr);
    Check(s && s->Connect() == S_OK, "connected to the printer");
    std::vector<uint8_t> job(printer == 0xD0 ? 200 * 1024 : 100);
    for (size_t i = 0; i < job.size(); ++i) job[i] = PatternByte(i);
    Check(s->Write(job.data(), static_cast<int>(job.size())) == static_cast<int>(job.size()),
          "the job is written");
    if (printer == 0xD0) {
      s->Close();
    } else {
      s.reset();  // released without a close: the data and the close in one go
    }
    Check(LastHostExit(15000) == 0x5A, "every byte reached the printer before its socket closed");
  }
  // Refused in the host: its HRESULT and step.
  {
    auto s = rb::OpenRfcomm(0xEE, spp, 0, true, &hr);
    Check(s != nullptr, "opened");
    Check(s->Connect() == HRESULT_FROM_WIN32(10065), "the host's WSAEHOSTUNREACH");
    const bt::RfcommFailure f = bt::LastRfcommFailure();
    Check(f.step == rb::kStepConnect && f.error == 10065 && f.host, "failed at connect, in the host");
    Check(LastHostEnded(5000), "the host of a failed connect ends");
  }
  // Close() ends a connect in progress.
  {
    auto s = rb::OpenRfcomm(0xC0, spp, 0, true, &hr);
    std::atomic<HRESULT> connected{S_FALSE};
    std::thread connector([&] { connected.store(s->Connect()); });
    Sleep(500);
    Check(connected.load() == S_FALSE, "the connect waits");
    s->Close();
    connector.join();
    Check(connected.load() == E_ABORT, "close ends it with E_ABORT");
    Check(LastHostEnded(5000), "and its host");
    Check(s->Connect() == E_ABORT, "a closed socket does not connect");
  }
  // A listener.
  {
    auto refused = rb::ListenRfcomm(L"other", spp, false, &hr);
    Check(!refused && hr == HRESULT_FROM_WIN32(10022) &&
              bt::LastRfcommFailure().step == rb::kStepRegister && bt::LastRfcommFailure().host,
          "a listen the host refused: its step");
    Check(LastHostEnded(5000), "its host ends");
    auto listener = rb::ListenRfcomm(L"relay test", spp, false, &hr);
    Check(listener && hr == S_OK && listener->Channel() == 7, "listening on channel 7");
    auto first = listener->Accept(5000, &hr);
    Check(first && hr == S_OK && first->Remote() == 0xA1 && first->Channel() == 7, "the first connection");
    auto second = listener->Accept(-1, &hr);
    Check(second && hr == S_OK && second->Remote() == 0xA2, "the second");
    Check(!listener->Accept(200, &hr) && hr == HRESULT_FROM_WIN32(WSAETIMEDOUT), "then a time-out");
    Check(ReadText(*second, 7) == "hello 2" && ReadText(*first, 7) == "hello 1", "each its own greeting");
    Check(Echo(*first, 100000) && Echo(*second, 5000), "each echoes");
    listener->Close();
    Check(!listener->Accept(-1, &hr) && hr == E_ABORT, "a closed listener accepts nothing");
    Check(!LastHostEnded(300), "its connections keep the host");
    Check(Echo(*second, 70000), "and outlive the listener");
    first->Close();
    Check(!LastHostEnded(300), "one still does");
    second->Close();
    Check(LastHostEnded(5000), "the host ends with the last");
  }
  // At most 32 connections at once; a closed one frees its place once its host is gone.
  {
    std::vector<std::shared_ptr<bt::Socket>> open;
    for (int i = 0; i < 32; ++i) {
      open.push_back(rb::OpenRfcomm(0xE0, GUID{}, 1 + i % 30, false, &hr));
      Check(open.back()->Connect() == S_OK, "one of 32 connections");
    }
    auto more = rb::OpenRfcomm(0xE0, GUID{}, 1, false, &hr);
    const size_t started = Hosts();
    Check(more->Connect() == HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES) && Hosts() == started &&
              bt::LastRfcommFailure().step == rb::kStepHost,
          "the 33rd is refused without a host");
    open.front()->Close();
    bool connected = false;
    for (int i = 0; i < 100 && !connected; ++i) {
      connected = more->Connect() == S_OK;
      if (!connected) Sleep(50);
    }
    Check(connected, "a place freed by a close is taken");
    Check(Echo(*more, 2000), "and it relays");
    open.clear();
    more.reset();
    std::lock_guard lock(g_hosts_lock);
    for (HANDLE h : g_hosts) Check(WaitForSingleObject(h, 10000) == WAIT_OBJECT_0, "every host ended");
  }

  // --- The paired devices and the wait for a change, on the listing's connection (#1026).
  {
    const size_t before = Hosts();
    rb::BondedList list;
    HRESULT failure = S_OK;
    Check(rb::RequestBonded(&list, &failure) && list.hr == 0 && list.devices.size() == 2 &&
              list.devices[0].address == 0xA1 && list.devices[0].connected &&
              list.devices[0].uuids.size() == 1 && list.devices[1].address == 0xB2 &&
              list.devices[1].address_type == 1 && Hosts() == before + 1,
          "the paired devices through the listing's connection");
    const size_t listing = Hosts();
    bool changed = false;
    ULONGLONG t0 = GetTickCount64();
    Check(rb::RequestChangeWait(777, nullptr, &changed, &failure) && changed &&
              GetTickCount64() - t0 < 700 && Hosts() == listing,
          "a change the host hears ends the wait, on the same connection");
    t0 = GetTickCount64();
    Check(rb::RequestChangeWait(300, nullptr, &changed, &failure) && !changed &&
              GetTickCount64() - t0 >= 250,
          "a wait with no change lasts its time");
    // The radio's state never waits behind the listing's connection.
    std::atomic<int> waited{0};
    std::thread waiter([&] {
      bool c = true;
      HRESULT f = S_OK;
      waited.store(rb::RequestChangeWait(8000, nullptr, &c, &f) && !c ? 1 : 2);
    });
    Sleep(300);
    rb::State state;
    t0 = GetTickCount64();
    Check(rb::QueryState(&state, &failure) && GetTickCount64() - t0 < 2000 && Hosts() == listing + 1,
          "the radio's state comes at once, on its own connection, while a wait holds the listing's");
    // A listing asked meanwhile ends the wait at once; the connection stays in step.
    t0 = GetTickCount64();
    Check(rb::RequestBonded(&list, &failure) && list.devices.size() == 2 &&
              GetTickCount64() - t0 < 3000 && Hosts() == listing + 1,
          "a listing ends the wait and is answered on the same connection");
    waiter.join();
    Check(waited.load() == 1, "the wait a listing ended answers no change");
    std::atomic<bool> flag{false};
    std::thread setter([&] {
      Sleep(200);
      flag.store(true);
    });
    t0 = GetTickCount64();
    Check(rb::RequestChangeWait(8000, [&] { return flag.load(); }, &changed, &failure) && !changed &&
              GetTickCount64() - t0 < 3000,
          "the caller's cancel ends the wait");
    setter.join();
    Check(rb::RequestChangeWait(777, nullptr, &changed, &failure) && changed && Hosts() == listing + 1,
          "and the connection stays in step for the next wait");
    t0 = GetTickCount64();
    Check(rb::RequestChangeWait(5000, [] { return true; }, &changed, &failure) && !changed &&
              GetTickCount64() - t0 < 500,
          "a wait cancelled before it starts asks nothing");

    // The host's side of the protocol, raw.
    std::vector<uint8_t> reply;
    int32_t status = 0;
    HANDLE raw = gesher::binder_endpoint::OpenBluetoothRadioBroker();
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    Check(raw != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(raw, &mode, nullptr, nullptr),
          "a raw connection");
    Check(RawSend(raw, rb::kWaitCancel, {}) && RawSend(raw, rb::kBonded, {}) &&
              RawAnswer(raw, &status, &reply, 5000) && status == rb::kOk &&
              rb::DecodeBonded(reply, &list) && list.devices.size() == 2,
          "a kWaitCancel that crossed its wait's answer is dropped, unanswered");
    std::vector<uint8_t> wait;
    rb::EncodeWaitChange(5000, &wait);
    t0 = GetTickCount64();
    Check(RawSend(raw, rb::kWaitChange, wait) && RawSend(raw, rb::kWaitCancel, {}) &&
              RawAnswer(raw, &status, &reply, 3000) && status == rb::kOk && reply == std::vector<uint8_t>{0} &&
              GetTickCount64() - t0 < 2000,
          "kWaitCancel ends the host's wait, whose answer still comes");
    Check(RawSend(raw, rb::kWaitChange, wait) && RawSend(raw, rb::kGetState, {}) &&
              !RawAnswer(raw, &status, &reply, 2000) && LastHostEnded(5000),
          "any other frame during a wait ends the connection");
    CloseHandle(raw);
    raw = gesher::binder_endpoint::OpenBluetoothRadioBroker();
    Check(raw != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(raw, &mode, nullptr, nullptr),
          "another raw connection");
    Check(RawSend(raw, rb::kWaitChange, {0, 0, 0, 0}) && RawAnswer(raw, &status, &reply, 3000) &&
              status == rb::kInvalid && reply.empty() && LastHostEnded(5000),
          "a wait of 0 ms is refused, and the connection ends");
    CloseHandle(raw);
    raw = gesher::binder_endpoint::OpenBluetoothRadioBroker();
    Check(raw != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(raw, &mode, nullptr, nullptr) &&
              RawSend(raw, rb::kWaitCancel, {1}) && !RawAnswer(raw, &status, &reply, 1000) &&
              LastHostEnded(5000),
          "a kWaitCancel with a payload ends the connection");
    CloseHandle(raw);
  }

  // --- LE scans (#1026): a connection (a host) per mode, kept 5 s past its last stop.
  {
    const size_t before = Hosts();
    HRESULT shr = E_FAIL;
    bt::Advertisement adv;
    auto first = rb::StartLeScan(true, &shr);
    Check(first && shr == S_OK && Hosts() == before + 1 && first->Next(&adv, 5000) && adv.connectable &&
              adv.data == std::vector<uint8_t>({0x02, 0x01, 0x06}),
          "an active scan's reports through its host");
    HANDLE active_host;
    {
      std::lock_guard lock(g_hosts_lock);
      active_host = g_hosts.back();
    }
    first->Stop();
    first.reset();
    Sleep(500);
    auto again = rb::StartLeScan(true, &shr);
    Check(again && Hosts() == before + 1 && again->Next(&adv, 5000) && adv.connectable,
          "an active scan that starts within 5 s of the last stop takes up the running host");
    auto passive = rb::StartLeScan(false, &shr);
    Check(passive && Hosts() == before + 2 && passive->Next(&adv, 5000) && !adv.connectable,
          "a passive scan has a host of its own");
    HANDLE passive_host;
    {
      std::lock_guard lock(g_hosts_lock);
      passive_host = g_hosts.back();
    }
    again.reset();  // a scan dropped stops
    passive->Stop();
    passive.reset();
    Check(WaitForSingleObject(active_host, 2000) == WAIT_TIMEOUT &&
              WaitForSingleObject(passive_host, 0) == WAIT_TIMEOUT,
          "2 s after the last stops both hosts still run");
    Check(WaitForSingleObject(active_host, 10000) == WAIT_OBJECT_0 &&
              WaitForSingleObject(passive_host, 10000) == WAIT_OBJECT_0,
          "and both end once their linger is over");
    auto later = rb::StartLeScan(true, &shr);
    Check(later && Hosts() == before + 3 && later->Next(&adv, 5000), "after the linger a scan starts a new host");
    later.reset();
    Check(LastHostEnded(12000), "whose host ends too");
  }
  std::printf("PASS: RFCOMM relay over Windows pipes (%zu hosts)\n", Hosts());
  return 0;
}
