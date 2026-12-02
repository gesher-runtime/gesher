// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Included only by the disposable actual-SCM launch fixture.
DWORD PrivateBrokerNetworkProbe() {
  HANDLE raw = nullptr;
  Require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw), "private-broker-self-token-query");
  Handle token(raw);
  DWORD contained = TRUE, bytes = 0;
  Require(GetTokenInformation(raw, TokenIsAppContainer, &contained, sizeof(contained), &bytes) && !contained,
      "private-broker-native-token", ERROR_ACCESS_DENIED);
  auto expected = RuntimeSid(), actual = User(raw);
  Require(EqualSid(expected.data(), actual.data()), "private-broker-private-identity", ERROR_ACCESS_DENIED);
  HMODULE sockets = LoadLibraryW(L"ws2_32.dll");
  Require(sockets != nullptr, "private-broker-load-winsock");
#define BROKER_SOCKET_API(name) \
  const auto name = reinterpret_cast<decltype(&::name)>(GetProcAddress(sockets, #name)); \
  Require(name != nullptr, "private-broker-api-" #name, ERROR_PROC_NOT_FOUND)
  BROKER_SOCKET_API(WSAStartup); BROKER_SOCKET_API(WSACleanup);
  BROKER_SOCKET_API(socket); BROKER_SOCKET_API(closesocket); BROKER_SOCKET_API(bind);
  BROKER_SOCKET_API(listen); BROKER_SOCKET_API(connect); BROKER_SOCKET_API(accept);
  BROKER_SOCKET_API(getsockname); BROKER_SOCKET_API(send); BROKER_SOCKET_API(recv);
  BROKER_SOCKET_API(sendto); BROKER_SOCKET_API(recvfrom); BROKER_SOCKET_API(setsockopt);
#undef BROKER_SOCKET_API
  WSADATA data{};
  Require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "private-broker-winsock-start");
  const DWORD timeout = 2000;
  for (int type : {SOCK_STREAM, SOCK_DGRAM}) {
    SOCKET server = socket(AF_INET, type, 0), client = socket(AF_INET, type, 0);
    Require(server != INVALID_SOCKET && client != INVALID_SOCKET, "private-broker-native-sockets");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    // Network-order 127.0.0.1, without an imported byte-order helper.
    reinterpret_cast<BYTE*>(&address.sin_addr)[0] = 127;
    reinterpret_cast<BYTE*>(&address.sin_addr)[3] = 1;
    Require(bind(server, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
        "private-broker-loopback-bind");
    int length = sizeof(address);
    Require(getsockname(server, reinterpret_cast<sockaddr*>(&address), &length) == 0,
        "private-broker-loopback-name");
    SOCKET reader = server;
    if (type == SOCK_STREAM) {
      Require(listen(server, 1) == 0 &&
          connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
          "private-broker-loopback-tcp-connect");
      reader = accept(server, nullptr, nullptr);
      Require(reader != INVALID_SOCKET, "private-broker-loopback-tcp-accept");
    }
    Require(setsockopt(reader, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0,
        "private-broker-receive-timeout");
    const char payload[] = "native-private-network";
    char received[sizeof(payload)]{};
    const int sent = type == SOCK_STREAM ? send(client, payload, sizeof(payload), 0) :
        sendto(client, payload, sizeof(payload), 0, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    Require(sent == static_cast<int>(sizeof(payload)), "private-broker-loopback-send");
    size_t offset = 0;
    do {
      const int got = type == SOCK_STREAM ? recv(reader, received + offset, static_cast<int>(sizeof(received) - offset), 0) :
          recvfrom(reader, received, sizeof(received), 0, nullptr, nullptr);
      Require(got > 0, "private-broker-loopback-receive");
      offset += static_cast<size_t>(got);
    } while (type == SOCK_STREAM && offset < sizeof(received));
    Require(offset == sizeof(payload) && std::memcmp(received, payload, sizeof(payload)) == 0,
        "private-broker-loopback-real-payload", ERROR_INVALID_DATA);
    if (reader != server) closesocket(reader);
    closesocket(client); closesocket(server);
  }
  WSACleanup(); FreeLibrary(sockets);
  return ERROR_SUCCESS;
}

void PrivateBrokerNetwork(const storage::ProtectedIdentity& identity, PSID capability,
                          PSID desktop_user, GuestLoaderTrace* trace) {
  wchar_t windows[MAX_PATH]{};
  Require(GetWindowsDirectoryW(windows, MAX_PATH) != 0, "private-broker-windows-directory");
  std::wstring environment = L"SystemRoot=" + std::wstring(windows);
  environment.append(2, L'\0');
  storage::AuthorityLaunchSpec spec{config.image.c_str(), config.directory.c_str(),
      L"--private-broker-network-probe", environment, {}, identity.sid(), identity.session(),
      nullptr, service_job.get()};
  // Exercise the identical production private-broker launch with tiny native
  // controls before the MSVC fixture. These images have no CRT dependency,
  // distinguishing Windows DLL startup from the witness's own C++ startup.
  for (const auto* name : {L"guest-kernel32.exe", L"guest-user32.exe"}) {
    const auto image = config.directory + L"\\" + name;
    auto loader_spec = spec;
    loader_spec.executable = image.c_str(); loader_spec.arguments = {};
    Check(container::Grant(image, identity.sid(), FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, false),
        "private-broker-loader-image-access");
    std::unique_ptr<storage::AuthorityLaunch> loader;
    const char* loader_stage = nullptr;
    Check(storage::AuthorityLaunch::CreatePrivateBroker(identity, loader_spec, &loader, &loader_stage),
        loader_stage ? loader_stage : "private-broker-loader-create");
    Check(loader->Resume(), "private-broker-loader-resume");
    Require(WaitForSingleObject(loader->process(), 10000) == WAIT_OBJECT_0,
        "private-broker-loader-wait", ERROR_TIMEOUT);
    DWORD code = ERROR_INVALID_DATA;
    Require(GetExitCodeProcess(loader->process(), &code), "private-broker-loader-exit");
    if (code == 0xc0000142 && config.lowbox_iat_trace &&
        std::wstring_view(name) == L"guest-user32.exe") {
      // Diagnose only disposable copies through the unchanged native broker
      // launch. Preserve the failed eager-import result as the contract result.
      // In particular, the debugger and late import are never a launch fallback.
      ObserveGuestLoaderTrace(identity.token(), spec, *loader, identity.sid(), capability,
          desktop_user, trace, false, &identity);
      GuestLoaderTrace gdi{};
      ObserveGuestLoaderTrace(identity.token(), spec, *loader, identity.sid(), capability,
          desktop_user, &gdi, true, &identity);
      AppendGdiTrace(gdi, trace);
    }
    Check(code, std::wstring_view(name) == L"guest-kernel32.exe" ?
        "private-broker-kernel32-initialization" : "private-broker-user32-initialization");
  }
  std::unique_ptr<storage::AuthorityLaunch> broker;
  const char* stage = nullptr;
  Check(storage::AuthorityLaunch::CreatePrivateBroker(identity, spec, &broker, &stage), stage ? stage : "private-broker-create");
  // Verify the production process object is closed to ordinary desktop control.
  HANDLE desktop_raw = nullptr;
  Require(WTSQueryUserToken(identity.session(), &desktop_raw), "private-broker-desktop-token");
  Handle desktop(desktop_raw);
  HANDLE ordinary_raw = nullptr;
  Require(CreateRestrictedToken(desktop_raw, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr,
      0, nullptr, &ordinary_raw), "private-broker-desktop-disable-privileges");
  Handle ordinary(ordinary_raw);
  Require(ImpersonateLoggedOnUser(ordinary_raw), "private-broker-desktop-impersonation");
  HANDLE opened = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_VM_WRITE, FALSE, broker->pid());
  const DWORD denied = GetLastError();
  if (!RevertToSelf()) std::abort();
  if (opened) CloseHandle(opened);
  Require(!opened && denied == ERROR_ACCESS_DENIED, "private-broker-desktop-control-denied", denied);
  Check(broker->Resume(), "private-broker-resume");
  Require(WaitForSingleObject(broker->process(), 10000) == WAIT_OBJECT_0, "private-broker-network-probe-wait", ERROR_TIMEOUT);
  DWORD exit = ERROR_INVALID_DATA;
  Require(GetExitCodeProcess(broker->process(), &exit), "private-broker-network-probe-exit");
  Check(exit, "private-broker-network-probe");
  std::puts("PASS: actual closed private broker identity and native TCP/UDP loopback payloads; app-to-broker policy is a separate contract");
}
