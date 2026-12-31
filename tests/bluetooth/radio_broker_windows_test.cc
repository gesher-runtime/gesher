// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Runs the production gesher-media-host.exe in Kind::kBluetoothRadio (11) mode
// against the host's real Windows Bluetooth radio with a live policy pipe. It
// only reads the radio's state (a PC without a radio answers "no adapter"),
// runs one classic inquiry of a second (a PC without a radio answers its
// failure) and never switches the radio: the one switch request it sends
// carries an invalid flag, which the host must refuse and then end.
#include "../../compat/binder/desktop_media_wire.h"
#include "../../compat/binder/launch_channel.h"
#include "../../compat/devices/brokered_bluetooth_radio_wire.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace launch = gesher::binder_launch;
namespace media = gesher::binder::desktop_media_wire;
namespace rb = gesher::devices::bluetooth::radio_broker;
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

}  // namespace

int wmain(int argc, wchar_t** argv) {
  Check(argc == 2, "expected path to gesher-media-host.exe");
  OwnedHandle data, child_data, policy, child_policy;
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
  std::wstring cmd = std::wstring(L"\"") + argv[1] + L"\" 11 1 0 \"\"";
  PROCESS_INFORMATION pi{};
  BOOL started = CreateProcessW(argv[1], cmd.data(), nullptr, nullptr, TRUE,
                                CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                nullptr, nullptr, &si.StartupInfo, &pi);
  DeleteProcThreadAttributeList(attrs);
  Check(started, "start gesher-media-host");
  OwnedHandle process(pi.hProcess), thread(pi.hThread);
  child_data.reset();
  child_policy.reset();
  null.reset();

  std::atomic<bool> running{true};
  std::thread policy_thread([&] {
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

  int32_t status = -1;
  std::vector<uint8_t> reply;
  rb::State state;
  Check(Exchange(data.get(), rb::kGetState, {}, &status, &reply) && status == rb::kOk,
        "kGetState exchange");
  Check(rb::DecodeState(reply, &state), "kGetState reply well-formed");
  // Twice: the second answer comes from the host's cached adapter.
  Check(Exchange(data.get(), rb::kGetState, {}, &status, &reply) && status == rb::kOk &&
            rb::DecodeState(reply, &state),
        "kGetState again");

  // A classic inquiry as the desktop user (#951): a well-formed answer, whatever it found.
  rb::Inquiry inquiry;
  Check(Exchange(data.get(), rb::kInquiry, {1}, &status, &reply) && status == rb::kOk &&
            rb::DecodeInquiry(reply, &inquiry),
        "kInquiry reply well-formed");

  Check(Exchange(data.get(), rb::kSetState, {2}, &status, &reply) && status == rb::kInvalid &&
            reply.empty(),
        "invalid switch flag rejected");

  DWORD waited = WaitForSingleObject(process.get(), 5000);
  running.store(false);
  policy_thread.join();
  if (waited != WAIT_OBJECT_0) TerminateProcess(process.get(), ERROR_TIMEOUT);
  Check(waited == WAIT_OBJECT_0, "helper exits after an invalid request");

  std::printf("PASS: gesher-media-host Kind::kBluetoothRadio (present=%d on=%d path=%u "
              "radio_state=%ld hr=0x%08lX; inquiry hr=0x%08lX found=%zu; invalid_closed=true)\n",
              state.present ? 1 : 0, state.on ? 1 : 0, static_cast<unsigned>(state.path),
              static_cast<long>(state.radio_state), static_cast<unsigned long>(state.hr),
              static_cast<unsigned long>(inquiry.hr), inquiry.devices.size());
  return 0;
}
