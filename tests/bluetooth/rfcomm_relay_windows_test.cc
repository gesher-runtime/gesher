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
// connection is closed.
//   rfcomm_relay_windows_test.exe <path to rfcomm_relay_windows_host.exe>
#include "../../compat/binder/launch_channel.h"
#include "../../compat/devices/brokered_bluetooth_radio.h"

#include <gesher/binder_endpoint.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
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
  std::printf("PASS: RFCOMM relay over Windows pipes (%zu hosts)\n", Hosts());
  return 0;
}
