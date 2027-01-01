// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Runs the production gesher-media-host.exe in Kind::kBluetoothRadio (11) mode
// against the host's real Windows Bluetooth radio with a live policy pipe. It
// only reads the radio's state (a PC without a radio answers "no adapter"),
// runs one classic inquiry of a second (a PC without a radio answers its
// failure) and never switches the radio: the one switch request it sends
// carries an invalid flag, which the host must refuse and then end. A second
// host makes an RFCOMM listener as the desktop user (#966): a well-formed
// answer (on a PC with a radio, S_OK and a channel), the listener closed by
// kClose, and the host's end once the connection closes. A third is asked an
// RFCOMM connect that is not valid, which it must refuse and then end. The
// first host also lists the paired devices and waits for a change, ended by its
// time-out and by kWaitCancel (#1026: well-formed answers), and
// a fourth runs an active LE scan's watcher for a second (#1026: a well-formed
// answer and well-formed report frames, on a PC with a radio, then the host's
// end once the connection closes).
#include "../../compat/binder/desktop_media_wire.h"
#include "../../compat/binder/launch_channel.h"
#include "../../compat/devices/brokered_bluetooth_le_scan.h"
#include "../../compat/devices/brokered_bluetooth_radio_wire.h"
#include "../../compat/devices/brokered_bluetooth_rfcomm.h"
#include <algorithm>
#include <atomic>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace launch = gesher::binder_launch;
namespace media = gesher::binder::desktop_media_wire;
namespace rb = gesher::devices::bluetooth::radio_broker;
namespace rf = gesher::devices::bluetooth::radio_broker::rfcomm;
namespace ls = gesher::devices::bluetooth::radio_broker::le_scan;
using gesher::binder_peer::OwnedHandle;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s (win32=%lu)\n", msg, GetLastError());
    std::exit(1);
  }
}

bool Exchange(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& request,
              int32_t* status, std::vector<uint8_t>* reply) {
  rb::Header hdr{rb::kMagic, op, static_cast<uint32_t>(request.size())};
  const ULONGLONG deadline = GetTickCount64() + 30000;
  if (!launch::Transfer(pipe, &hdr, sizeof(hdr), true, deadline)) return false;
  if (!request.empty() &&
      !launch::Transfer(pipe, const_cast<uint8_t*>(request.data()),
                        static_cast<DWORD>(request.size()), true, deadline))
    return false;
  rb::Header ans{};
  if (!launch::Transfer(pipe, &ans, sizeof(ans), false, deadline)) return false;
  if (ans.magic != rb::kMagic || ans.bytes > rb::kMaxReplyPayload) return false;
  reply->assign(ans.bytes, 0);
  if (ans.bytes && !launch::Transfer(pipe, reply->data(), ans.bytes, false, deadline)) return false;
  *status = static_cast<int32_t>(ans.op_or_status);
  return true;
}

// One gesher-media-host.exe in Kind::kBluetoothRadio mode, with a policy
// thread that answers its live checks.
struct Host {
  OwnedHandle data, process;
  std::atomic<bool> running{true};
  OwnedHandle policy;
  std::thread policy_thread;

  explicit Host(const wchar_t* image) {
    OwnedHandle child_data, child_policy;
    Check(launch::PrivatePipe(&data, &child_data) && launch::PrivatePipe(&policy, &child_policy),
          "private pipes");
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    Check(SetNamedPipeHandleState(data.get(), &mode, nullptr, nullptr), "data nonblocking");
    Check(SetNamedPipeHandleState(policy.get(), &mode, nullptr, nullptr), "policy nonblocking");
    OwnedHandle null(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, 0, nullptr));
    Check(null.get() != INVALID_HANDLE_VALUE, "nul");
    HANDLE inherited[] = {child_data.get(), child_policy.get(), null.get()};
    for (HANDLE h : inherited)
      Check(SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT), "inherit");
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    Check(InitializeProcThreadAttributeList(attrs, 1, 0, &bytes), "init attrs");
    Check(UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                    inherited, sizeof(inherited), nullptr, nullptr),
          "handle list");
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = inherited[0];
    si.StartupInfo.hStdOutput = inherited[1];
    si.StartupInfo.hStdError = inherited[2];
    si.lpAttributeList = attrs;
    std::wstring cmd = std::wstring(L"\"") + image + L"\" 11 1 0 \"\"";
    PROCESS_INFORMATION pi{};
    BOOL started = CreateProcessW(image, cmd.data(), nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                  nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    Check(started, "start gesher-media-host");
    process.reset(pi.hProcess);
    CloseHandle(pi.hThread);
    policy_thread = std::thread([this] {
      while (running.load()) {
        DWORD avail = 0;
        if (!PeekNamedPipe(policy.get(), nullptr, 0, nullptr, &avail, nullptr)) break;
        if (avail < sizeof(media::Policy)) {
          Sleep(2);
          continue;
        }
        media::Policy query{};
        if (!launch::Transfer(policy.get(), &query, sizeof(query), false, GetTickCount64() + 1500))
          break;
        uint32_t ans = (query.magic == media::kMagic && query.check == media::Check::kLive) ? 1u : 0u;
        if (!launch::Transfer(policy.get(), &ans, sizeof(ans), true, GetTickCount64() + 1500))
          break;
      }
    });
  }

  // Whether the host ended within `ms`.
  bool Ended(DWORD ms) {
    const DWORD waited = WaitForSingleObject(process.get(), ms);
    running.store(false);
    if (policy_thread.joinable()) policy_thread.join();
    if (waited != WAIT_OBJECT_0) TerminateProcess(process.get(), ERROR_TIMEOUT);
    return waited == WAIT_OBJECT_0;
  }
  ~Host() {
    running.store(false);
    if (policy_thread.joinable()) policy_thread.join();
  }
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
  Check(argc == 2, "expected path to gesher-media-host.exe");
  Host host(argv[1]);
  HANDLE data = host.data.get();

  int32_t status = -1;
  std::vector<uint8_t> reply;
  rb::State state;
  Check(Exchange(data, rb::kGetState, {}, &status, &reply) && status == rb::kOk,
        "kGetState exchange");
  Check(rb::DecodeState(reply, &state), "kGetState reply well-formed");
  // Twice: the second answer comes from the host's cached adapter.
  Check(Exchange(data, rb::kGetState, {}, &status, &reply) && status == rb::kOk &&
            rb::DecodeState(reply, &state),
        "kGetState again");

  // A classic inquiry as the desktop user (#951): a well-formed answer, whatever it found.
  rb::Inquiry inquiry;
  Check(Exchange(data, rb::kInquiry, {1}, &status, &reply) && status == rb::kOk &&
            rb::DecodeInquiry(reply, &inquiry),
        "kInquiry reply well-formed");

  // The paired devices as the desktop user (#1026): a well-formed answer, whatever they are.
  rb::BondedList bonded;
  Check(Exchange(data, rb::kBonded, {}, &status, &reply) && status == rb::kOk &&
            rb::DecodeBonded(reply, &bonded),
        "kBonded reply well-formed");
  // A wait for a change (#1026): a well-formed answer at its end, whatever Windows
  // announced meanwhile, and at once after kWaitCancel.
  std::vector<uint8_t> wait;
  bool changed = false;
  rb::EncodeWaitChange(300, &wait);
  Check(Exchange(data, rb::kWaitChange, wait, &status, &reply) && status == rb::kOk &&
            rb::DecodeWaitChangeAnswer(reply, &changed),
        "kWaitChange answer well-formed");
  {
    rb::EncodeWaitChange(10000, &wait);
    rb::Header hdr{rb::kMagic, rb::kWaitChange, static_cast<uint32_t>(wait.size())};
    rb::Header cancel{rb::kMagic, rb::kWaitCancel, 0};
    const ULONGLONG started = GetTickCount64();
    const ULONGLONG deadline = started + 15000;
    Check(launch::Transfer(data, &hdr, sizeof(hdr), true, deadline) &&
              launch::Transfer(data, wait.data(), static_cast<DWORD>(wait.size()), true, deadline) &&
              launch::Transfer(data, &cancel, sizeof(cancel), true, deadline),
          "a wait and its cancel sent");
    rb::Header ans{};
    std::vector<uint8_t> answer(1);
    Check(launch::Transfer(data, &ans, sizeof(ans), false, deadline) && ans.magic == rb::kMagic &&
              ans.op_or_status == rb::kOk && ans.bytes == 1 &&
              launch::Transfer(data, answer.data(), 1, false, deadline) &&
              rb::DecodeWaitChangeAnswer(answer, &changed) && GetTickCount64() - started < 5000,
          "kWaitCancel ends the host's wait at once, with its answer");
  }

  Check(Exchange(data, rb::kSetState, {2}, &status, &reply) && status == rb::kInvalid &&
            reply.empty(),
        "invalid switch flag rejected");
  Check(host.Ended(5000), "helper exits after an invalid request");

  // An RFCOMM listener as the desktop user (#966): Winsock refuses AF_BTH
  // sockets in the system server's AppContainer, not here.
  rb::RfcommAnswer listen;
  {
    Host listener(argv[1]);
    rb::RfcommListen request;
    request.uuid = {0x6f, 0x96, 0x60, 0x0b, 0x2c, 0x1d, 0x4e, 0x3a,
                    0x9b, 0x10, 0x2a, 0x55, 0x30, 0x96, 0x60, 0x01};
    request.name = "gesher radio broker test";
    std::vector<uint8_t> payload;
    Check(rb::EncodeRfcommListen(request, &payload), "listen request");
    Check(Exchange(listener.data.get(), rb::kRfcommListen, payload, &status, &reply) &&
              status == rb::kOk && rb::DecodeRfcommAnswer(reply, &listen),
          "kRfcommListen answer well-formed");
    if (listen.hr == 0) {
      // The listener's close: the host stops listening and keeps the connection.
      std::vector<uint8_t> close;
      rf::AppendFrame(&close, rf::kClose, 0);
      Check(launch::Transfer(listener.data.get(), close.data(), static_cast<DWORD>(close.size()),
                             true, GetTickCount64() + 5000),
            "kClose of the listener");
      Check(WaitForSingleObject(listener.process.get(), 500) == WAIT_TIMEOUT,
            "the host keeps the connection after the listener's close");
      Host again(argv[1]);
      rb::RfcommAnswer second;
      Check(Exchange(again.data.get(), rb::kRfcommListen, payload, &status, &reply) &&
                status == rb::kOk && rb::DecodeRfcommAnswer(reply, &second) && second.hr == 0,
            "the same UUID listens again once its record is gone");
      again.data.reset();
      Check(again.Ended(5000), "a listener's host ends when its connection closes");
    } else {
      Check(listener.Ended(5000), "a host whose listen failed ends");
    }
  }

  // A connect that is not valid (channel 31): refused, and the host ends.
  {
    Host bad(argv[1]);
    std::vector<uint8_t> payload(rb::kRfcommConnectBytes, 0);
    payload[7] = 1;                            // address 1
    payload[rb::kRfcommConnectBytes - 2] = 31;  // channel 31
    Check(Exchange(bad.data.get(), rb::kRfcommConnect, payload, &status, &reply) &&
              status == rb::kInvalid && reply.empty(),
          "a connect to channel 31 is refused");
    Check(bad.Ended(5000), "helper exits after an invalid connect");
  }

  // An active LE scan's watcher as the desktop user (#1026): its answer, then a
  // second of its reports, every frame well-formed; closing the connection ends the host.
  int32_t scan_hr = 0;
  size_t reports = 0;
  {
    Host scanner(argv[1]);
    std::vector<uint8_t> payload;
    rb::EncodeLeScan(true, &payload);
    Check(Exchange(scanner.data.get(), rb::kLeScan, payload, &status, &reply) &&
              status == rb::kOk && rb::DecodeLeScanAnswer(reply, &scan_hr),
          "kLeScan answer well-formed");
    if (scan_hr == 0) {
      auto feed = std::make_shared<ls::Feed>();
      auto tap = feed->Join();
      ls::FrameParser parser;
      std::vector<uint8_t> buffer(4096);
      const ULONGLONG until = GetTickCount64() + 1000;
      bool ok = true;
      while (ok && GetTickCount64() < until && !feed->Done()) {
        DWORD available = 0;
        if (!PeekNamedPipe(scanner.data.get(), nullptr, 0, nullptr, &available, nullptr)) break;
        if (available == 0) {
          Sleep(5);
          continue;
        }
        DWORD got = 0;
        const DWORD want = (std::min)(available, static_cast<DWORD>(buffer.size()));
        if (!ReadFile(scanner.data.get(), buffer.data(), want, &got, nullptr)) break;
        ok = parser.Feed(buffer.data(), got, [&feed](uint32_t type, const uint8_t* p, size_t n) {
          return feed->OnFrame(type, p, n);
        });
      }
      Check(ok, "the host's scan frames are well-formed");
      ls::Report r;
      while (tap->Next(&r, 0)) ++reports;
      scanner.data.reset();
      Check(scanner.Ended(5000), "a scan's host ends when its connection closes");
    } else {
      Check(scanner.Ended(5000), "a host whose watcher did not start ends");
    }
  }

  std::printf("PASS: gesher-media-host Kind::kBluetoothRadio (present=%d on=%d path=%u "
              "radio_state=%ld hr=0x%08lX; inquiry hr=0x%08lX found=%zu; paired hr=0x%08lX "
              "listed=%zu; invalid_closed=true; listen hr=0x%08lX step=%s channel=%u; "
              "LE scan hr=0x%08lX reports=%zu)\n",
              state.present ? 1 : 0, state.on ? 1 : 0, static_cast<unsigned>(state.path),
              static_cast<long>(state.radio_state), static_cast<unsigned long>(state.hr),
              static_cast<unsigned long>(inquiry.hr), inquiry.devices.size(),
              static_cast<unsigned long>(bonded.hr), bonded.devices.size(),
              static_cast<unsigned long>(listen.hr), rb::RfcommStepName(listen.step),
              static_cast<unsigned>(listen.channel), static_cast<unsigned long>(scan_hr), reports);
  return 0;
}
