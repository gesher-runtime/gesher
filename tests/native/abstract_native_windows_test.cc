// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Windows host test of the protected runtime's abstract AF_UNIX namespace
// (compat/binder/abstract_native.h, #733) over real Winsock AF_UNIX sockets,
// as the protected broker uses it: the table gets its own duplicate of an
// application's native socket, binds it to a private transport file, and
// connects a client's socket there after Android's connect policy. One
// table holds every caller's names (EADDRINUSE for each), a name refuses
// connections until it listens (ECONNREFUSED before EACCES, Linux's order),
// a denied caller gets EACCES and leaves the binding as it is, the
// application listens/accepts/sends natively, getsockname/getpeername's
// abstract name is recovered from the native name, and a name lives as long
// as its socket in any process: a second handle (fork, exec, SCM_RIGHTS)
// keeps it, closing the last one or the death of the process holding it
// frees it, with its transport file gone. The cross-process case binds a
// socket that another process created and listens on, as the broker does.
//
//   cl /nologo /std:c++17 /EHsc /W4 /WX /D_WIN32_WINNT=0x0A00 /DNOMINMAX
//      tests\native\abstract_native_windows_test.cc /Fe:abstract-native-test.exe
//      ws2_32.lib bcrypt.lib advapi32.lib
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
#include <aclapi.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

#include "../../compat/binder/abstract_native.h"

namespace {

namespace native = gesher::abstract_native;
namespace names = gesher::abstract_names;
namespace policy = gesher::android_connect;

int g_checks = 0;
int g_failures = 0;

void Check(const char* what, bool ok) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("%s: %s\n", what, ok ? "ok" : "FAIL");
  std::fflush(stdout);
}

policy::SecurityContext App(uint32_t uid, uint16_t target_sdk) {
  return names::ContextOf(names::Caller::kApplication, uid, policy::LaunchPolicy{policy::AppClass::kOrdinary, target_sdk});
}

const policy::SecurityContext kAppA = App(10061, 34);
const policy::SecurityContext kAppB = App(10062, 34);
const policy::SecurityContext kLegacyA = App(10063, 25);
const policy::SecurityContext kLegacyB = App(10064, 25);

struct Socket {
  SOCKET value = INVALID_SOCKET;
  Socket() = default;
  explicit Socket(SOCKET socket) : value(socket) {}
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  ~Socket() { Close(); }
  void Close() {
    if (value != INVALID_SOCKET) closesocket(value);
    value = INVALID_SOCKET;
  }
  bool valid() const { return value != INVALID_SOCKET; }
};

SOCKET NewUnix() { return socket(AF_UNIX, SOCK_STREAM, 0); }

// The broker's own duplicate of a socket, as binderd makes it from the
// application's process (here this one).
HANDLE Copy(SOCKET socket) {
  HANDLE copy = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(socket), GetCurrentProcess(), &copy, 0, FALSE,
                       DUPLICATE_SAME_ACCESS)) return nullptr;
  return copy;
}

int Connect(native::Table& table, SOCKET socket, const std::string& name, const policy::SecurityContext& client) {
  HANDLE copy = Copy(socket);
  const int result = table.Connect(copy, name, client);
  native::CloseCopy(copy);
  return result;
}

std::string Name(native::Table& table, SOCKET socket, bool peer) {
  HANDLE copy = Copy(socket);
  std::string name;
  const int result = table.Name(copy, peer, &name);
  native::CloseCopy(copy);
  return result == 0 ? name : std::string("<") + std::to_string(result) + ">";
}

std::string NativeName(SOCKET socket) {
  SOCKADDR_UN address{};
  int size = sizeof(address);
  if (getsockname(socket, reinterpret_cast<sockaddr*>(&address), &size) != 0) return {};
  return std::string(address.sun_path, strnlen(address.sun_path, sizeof(address.sun_path)));
}

bool Exchange(SOCKET from, SOCKET to, const char* bytes) {
  const int length = static_cast<int>(std::strlen(bytes));
  char received[16] = {};
  return send(from, bytes, length, 0) == length && recv(to, received, length, MSG_WAITALL) == length &&
         std::memcmp(received, bytes, static_cast<size_t>(length)) == 0;
}

void TestDirectory(const std::string& prefix) {
  Check("the transport directory exists and fits sun_path", !prefix.empty() && prefix.size() + 16 < 108);
  const std::string directory = prefix.substr(0, prefix.rfind('\\'));
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD error = GetNamedSecurityInfoA(directory.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                            nullptr, &acl, nullptr, &descriptor);
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  Check("the transport directory's access is its own, not inherited",
        error == ERROR_SUCCESS && GetSecurityDescriptorControl(descriptor, &control, &revision) &&
            (control & SE_DACL_PROTECTED) != 0);
  Check("only the broker's account and SYSTEM are granted the transport directory",
        error == ERROR_SUCCESS && acl != nullptr && acl->AceCount == 2);
  if (descriptor) LocalFree(descriptor);
  Check("preparing the directory again keeps it",
        native::PrivateDirectoryPrefix(directory.substr(0, directory.rfind('\\'))) == prefix);
}

void TestBindConnect(native::Table& table) {
  Socket unbound(NewUnix());
  Check("connect to a name nobody bound is ECONNREFUSED", Connect(table, unbound.value, "srv", kAppA) == -ECONNREFUSED);

  Socket server(NewUnix());
  Check("bind an abstract name", table.Bind(Copy(server.value), "srv", kAppA) == 0);
  Check("the bound socket's native name is a private transport file", NativeName(server.value).size() > 2);
  Socket rival(NewUnix());
  Check("another application's bind of the name is EADDRINUSE: one table",
        table.Bind(Copy(rival.value), "srv", kAppB) == -EADDRINUSE);
  Check("the same application's second socket gets EADDRINUSE too",
        table.Bind(Copy(rival.value), "srv", kAppA) == -EADDRINUSE);
  Check("binding a bound socket again is EINVAL", table.Bind(Copy(server.value), "srv2", kAppA) == -EINVAL);
  Check("a name that does not listen refuses an allowed caller",
        Connect(table, unbound.value, "srv", kAppA) == -ECONNREFUSED);
  Check("a name that does not listen refuses a denied caller before the policy (Linux's order)",
        Connect(table, unbound.value, "srv", kAppB) == -ECONNREFUSED);

  Check("the application listens natively", listen(server.value, 8) == 0);
  Socket denied(NewUnix());
  Check("another application targeting SDK 34 gets EACCES", Connect(table, denied.value, "srv", kAppB) == -EACCES);
  Socket client(NewUnix());
  Check("the binding application's process connects", Connect(table, client.value, "srv", kAppA) == 0);
  Socket accepted(accept(server.value, nullptr, nullptr));
  Check("the application accepts natively", accepted.valid());
  Check("bytes cross from the client", accepted.valid() && Exchange(client.value, accepted.value, "ping"));
  Check("bytes cross from the server", accepted.valid() && Exchange(accepted.value, client.value, "pong"));
  Check("the listener's abstract name comes from its native name", Name(table, server.value, false) == "srv");
  Check("the accepted socket's own name is the listener's", Name(table, accepted.value, false) == "srv");
  Check("the client's peer name is the abstract name", Name(table, client.value, true) == "srv");
  Check("an unbound socket has no abstract name", Name(table, denied.value, false) == "<" + std::to_string(-ENOENT) + ">");
  Check("a denied socket is left as it was: it connects once allowed",
        Connect(table, denied.value, "srv", kAppA) == 0);
  Check("a connected socket connects again with EISCONN", Connect(table, client.value, "srv", kAppA) == -EISCONN);
  Socket second(accept(server.value, nullptr, nullptr));
  Check("the second connection is accepted", second.valid());

  const std::string embedded("a\0b", 3);
  Socket first_nul(NewUnix()), prefix_only(NewUnix());
  Check("a name with an embedded NUL binds", table.Bind(Copy(first_nul.value), embedded, kAppA) == 0);
  Check("its bytes before the NUL are another name", table.Bind(Copy(prefix_only.value), "a", kAppA) == 0);
  Check("the embedded NUL survives the native name",
        listen(first_nul.value, 1) == 0 && Name(table, first_nul.value, false) == embedded);
  const std::string longest(107, 'x');
  Socket longest_socket(NewUnix());
  Check("a 107-byte name binds", table.Bind(Copy(longest_socket.value), longest, kAppA) == 0);
  Socket too_long(NewUnix());
  Check("a 108-byte name is EINVAL", table.Bind(Copy(too_long.value), std::string(108, 'x'), kAppA) == -EINVAL);

  Socket legacy(NewUnix());
  Check("a legacy app (SDK 25) binds", table.Bind(Copy(legacy.value), "legacy", kLegacyA) == 0 &&
                                           listen(legacy.value, 1) == 0);
  Socket legacy_client(NewUnix());
  Check("another legacy app (SDK 25) connects: same domain and level",
        Connect(table, legacy_client.value, "legacy", kLegacyB) == 0);
  Socket modern_client(NewUnix());
  Check("an SDK 34 app cannot connect to it: another domain",
        Connect(table, modern_client.value, "legacy", kAppA) == -EACCES);
}

void TestLifetime(native::Table& table) {
  Socket server(NewUnix());
  Check("bind and listen for the lifetime cases",
        table.Bind(Copy(server.value), "life", kAppA) == 0 && listen(server.value, 4) == 0);
  const std::string file = NativeName(server.value);
  // A second handle of the socket, as fork, exec or SCM_RIGHTS leaves in a
  // process: closing the first does not free the name.
  Socket carried(reinterpret_cast<SOCKET>(Copy(server.value)));
  server.Close();
  table.Reap();
  Socket rival(NewUnix());
  Check("a carried socket keeps its name after the binder closes its handle",
        table.Bind(Copy(rival.value), "life", kAppB) == -EADDRINUSE);
  Socket client(NewUnix());
  Check("the carried listener still takes connections", Connect(table, client.value, "life", kAppA) == 0);
  Socket accepted(accept(carried.value, nullptr, nullptr));
  Check("and its holder accepts them", accepted.valid() && Exchange(client.value, accepted.value, "life"));
  carried.Close();
  Socket late(NewUnix());
  Check("after the last handle closes, connect is ECONNREFUSED at once",
        Connect(table, late.value, "life", kAppA) == -ECONNREFUSED);
  Check("and the name's transport file is gone", GetFileAttributesA(file.c_str()) == INVALID_FILE_ATTRIBUTES);
  Check("the name is free for any caller", table.Bind(Copy(rival.value), "life", kAppB) == 0);

  const size_t before = table.Size();
  {
    Socket closed(NewUnix());
    Check("bind a name and close it", table.Bind(Copy(closed.value), "reaped", kAppA) == 0);
  }
  table.Reap();
  Check("the collector frees a closed socket's name", table.Size() == before);
  Socket again(NewUnix());
  Check("and the name binds again", table.Bind(Copy(again.value), "reaped", kAppB) == 0);
}

// The child: an application process whose socket the broker (the parent)
// binds. It reports its socket, listens when told, accepts and echoes.
int Child() {
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 2;
  Socket socket_(NewUnix());
  if (!socket_.valid()) return 3;
  std::printf("%llu\n", static_cast<unsigned long long>(socket_.value));
  std::fflush(stdout);
  char line[32] = {};
  if (!std::fgets(line, sizeof(line), stdin) || std::strcmp(line, "listen\n") != 0) return 4;
  if (listen(socket_.value, 4) != 0) return 5;
  std::printf("listening\n");
  std::fflush(stdout);
  Socket accepted(accept(socket_.value, nullptr, nullptr));
  char bytes[4];
  if (!accepted.valid() || recv(accepted.value, bytes, 4, MSG_WAITALL) != 4 || send(accepted.value, bytes, 4, 0) != 4)
    return 6;
  std::printf("done\n");
  std::fflush(stdout);
  if (!std::fgets(line, sizeof(line), stdin) || std::strcmp(line, "exit\n") != 0) return 7;
  return 0;
}

bool ReadLine(HANDLE pipe, std::string* line) {
  line->clear();
  for (;;) {
    char c;
    DWORD done = 0;
    if (!ReadFile(pipe, &c, 1, &done, nullptr) || done != 1) return false;
    if (c == '\n') return true;
    if (c != '\r') *line += c;
  }
}

bool WriteLine(HANDLE pipe, const char* line) {
  DWORD done = 0;
  return WriteFile(pipe, line, static_cast<DWORD>(std::strlen(line)), &done, nullptr) && done == std::strlen(line);
}

void TestOtherProcess(native::Table& table) {
  wchar_t executable[MAX_PATH];
  GetModuleFileNameW(nullptr, executable, MAX_PATH);
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE out_read = nullptr, out_write = nullptr, in_read = nullptr, in_write = nullptr;
  CreatePipe(&out_read, &out_write, &inherit, 0);
  CreatePipe(&in_read, &in_write, &inherit, 0);
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = in_read;
  startup.hStdOutput = out_write;
  startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  std::wstring command = std::wstring(L"\"") + executable + L"\" --child";
  PROCESS_INFORMATION child{};
  const bool started = CreateProcessW(executable, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                      &startup, &child) != FALSE;
  CloseHandle(out_write);
  CloseHandle(in_read);
  Check("start an application process", started);
  if (!started) return;
  std::string line;
  const bool reported = ReadLine(out_read, &line);
  HANDLE copy = nullptr;
  const bool duplicated = reported &&
      DuplicateHandle(child.hProcess, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(std::stoull(line))),
                      GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
  Check("duplicate the other process's socket, as the broker does", duplicated);
  Check("bind the other process's socket to a name", duplicated && table.Bind(copy, "process", kAppA) == 0);
  Check("it listens natively once bound",
        WriteLine(in_write, "listen\n") && ReadLine(out_read, &line) && line == "listening");
  Socket client(NewUnix());
  Check("a connect reaches the other process's listener", Connect(table, client.value, "process", kAppA) == 0);
  char echo[4] = {};
  Check("the other process accepts and echoes",
        send(client.value, "abcd", 4, 0) == 4 && recv(client.value, echo, 4, MSG_WAITALL) == 4 &&
            std::memcmp(echo, "abcd", 4) == 0 && ReadLine(out_read, &line) && line == "done");
  Check("the client's peer name is the other process's abstract name",
        Name(table, client.value, true) == "process");
  Socket rival(NewUnix());
  Check("the name is held while that process lives",
        table.Bind(Copy(rival.value), "process", kAppB) == -EADDRINUSE);
  WriteLine(in_write, "exit\n");
  DWORD code = 1;
  Check("the other process exits",
        WaitForSingleObject(child.hProcess, 10000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.hProcess, &code) &&
            code == 0);
  Socket late(NewUnix());
  Check("the death of the process holding the socket frees the name",
        Connect(table, late.value, "process", kAppA) == -ECONNREFUSED &&
            table.Bind(Copy(rival.value), "process", kAppB) == 0);
  CloseHandle(child.hProcess);
  CloseHandle(child.hThread);
  CloseHandle(out_read);
  CloseHandle(in_write);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc == 2 && std::wcscmp(argv[1], L"--child") == 0) return Child();
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    std::printf("FAIL  WSAStartup\n");
    return 1;
  }
  char temporary[MAX_PATH + 1];
  const DWORD length = GetTempPathA(sizeof(temporary), temporary);
  const std::string parent = std::string(temporary, length) + "gesher-ant";
  CreateDirectoryA(parent.c_str(), nullptr);
  const std::string prefix = native::PrivateDirectoryPrefix(parent);
  TestDirectory(prefix);
  {
    native::Table unavailable{std::string()};
    Socket socket_(NewUnix());
    Check("without a transport directory, bind is EOPNOTSUPP",
          unavailable.Bind(Copy(socket_.value), "x", kAppA) == -EOPNOTSUPP);
  }
  {
    native::Table table(prefix);
    TestBindConnect(table);
    TestLifetime(table);
    TestOtherProcess(table);
  }
  WIN32_FIND_DATAA found;
  const std::string directory = prefix.substr(0, prefix.rfind('\\'));
  HANDLE search = FindFirstFileA((directory + "\\*-*").c_str(), &found);
  const bool empty = search == INVALID_HANDLE_VALUE;
  if (search != INVALID_HANDLE_VALUE) FindClose(search);
  Check("no transport file is left once the table is gone", empty);
  std::printf("abstract AF_UNIX (protected broker): %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
