// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Runs the production gesher-media-host.exe in Kind::kWifi (10) mode against
// the host's real Windows WLAN service with a live policy pipe. Does not print
// SSIDs, BSSIDs, or scan contents. Does not change Windows Wi-Fi connections.
#include "../../compat/binder/desktop_media_wire.h"
#include "../../compat/binder/launch_channel.h"
#include "../../compat/net/brokered_wifi_wire.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace launch = gesher::binder_launch;
namespace media = gesher::binder::desktop_media_wire;
namespace wb = gesher::net::wifi_broker;
using gesher::binder_peer::OwnedHandle;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s (win32=%lu)\n", msg, GetLastError());
    std::exit(1);
  }
}

bool WriteChunked(HANDLE pipe, const void* data, size_t size, ULONGLONG deadline) {
  const auto* cursor = static_cast<const uint8_t*>(data);
  while (size != 0) {
    const DWORD chunk = static_cast<DWORD>(size < 2048 ? size : 2048);
    if (!launch::Transfer(pipe, const_cast<uint8_t*>(cursor), chunk, true, deadline)) return false;
    cursor += chunk;
    size -= chunk;
  }
  return true;
}

bool Exchange(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& request,
              int32_t* status, std::vector<uint8_t>* reply) {
  wb::Header hdr{wb::kMagic, op, static_cast<uint32_t>(request.size())};
  const ULONGLONG deadline = GetTickCount64() + 10000;
  if (!WriteChunked(pipe, &hdr, sizeof(hdr), deadline)) return false;
  if (!request.empty() && !WriteChunked(pipe, request.data(), request.size(), deadline)) return false;
  wb::Header ans{};
  if (!launch::Transfer(pipe, &ans, sizeof(ans), false, deadline)) return false;
  if (ans.magic != wb::kMagic || ans.bytes > wb::kMaxReplyPayload) return false;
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
  std::wstring cmd = std::wstring(L"\"") + argv[1] + L"\" 10 1 0 \"\"";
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
  Check(Exchange(data.get(), wb::kHardware, {}, &status, &reply) && status == wb::kOk,
        "kHardware exchange");
  std::string hw(reply.begin(), reply.end());
  Check(hw.empty() || hw.rfind("hw\t", 0) == 0, "kHardware format");

  Check(Exchange(data.get(), wb::kSnapshot, {0}, &status, &reply) && status == wb::kOk,
        "kSnapshot(0) exchange");
  std::string snap(reply.begin(), reply.end());
  Check(snap.empty() || snap.rfind("ok\t", 0) == 0, "kSnapshot format");

  Check(Exchange(data.get(), 99, {}, &status, &reply) && status == wb::kInvalid,
        "invalid op rejected");

  DWORD waited = WaitForSingleObject(process.get(), 5000);
  running.store(false);
  policy_thread.join();
  if (waited != WAIT_OBJECT_0) TerminateProcess(process.get(), ERROR_TIMEOUT);
  Check(waited == WAIT_OBJECT_0, "helper exits after invalid op");

  std::printf("PASS: gesher-media-host Kind::kWifi (hardware_len=%zu, snapshot_len=%zu, invalid_closed=true)\n",
              hw.size(), snap.size());
  return 0;
}
