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
// application listens/accepts/sends/shuts down natively through the new
// handle gesher-base takes after the broker's reply (abstract_handle.h
// CurrentHandle: its own handle keeps the Winsock context it had before the
// broker's bind or connect), which keeps the socket's blocking mode and
// receive timeout and names the socket and its peer, getsockname/getpeername's
// abstract name is recovered from the native name, and a name lives as long
// as its socket in any process: a second handle (fork, exec, SCM_RIGHTS)
// keeps it, closing the last one or the death of the process holding it
// frees it, with its transport file gone. The cross-process case binds a
// socket that another process created and listens on, as the broker does.
//
// The transport directory is taken only as the protected session makes it
// (abstract_transport_windows.h: a plain directory owned by SYSTEM,
// Administrators or the broker, a protected DACL of those three), never one
// that inherits access, grants anyone else or an AppContainer, or does not
// leave a transport sun_path's 107 bytes. Only sockets of the Windows socket
// driver reach Winsock (a pipe, file, event or process handle: ENOTSOCK); a
// socket with a native name (a path, an accepted socket's) cannot bind an
// abstract one (EINVAL); and a UID and the environment hold a bounded number
// of names (ENOMEM).
//
// A directory the session refuses is removed with what is in it (transports,
// files, folders, read-only ones too), never through a junction or a hard
// link, which stop the removal and are left as they are with what they lead
// to; then it is made again, or, at a link, binderd goes without one
// (abstract_transport.h PrepareDirectory).
//
// A failed check prints what it saw (a WSA error, a result, what a removal
// left), and "note:" lines, which are not checks, record what each handle of
// a socket reports after the broker bound or connected it through another.
//
//   cl /nologo /std:c++17 /EHsc /W4 /WX /D_WIN32_WINNT=0x0A00 /DNOMINMAX
//      tests\native\abstract_native_windows_test.cc /Fe:abstract-native-test.exe
//      ws2_32.lib bcrypt.lib advapi32.lib
#include <winsock2.h>
#include <afunix.h>
#include <mswsock.h>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "../../compat/binder/abstract_native.h"

namespace {

namespace native = gesher::abstract_native;
namespace transport = gesher::abstract_transport;
namespace names = gesher::abstract_names;
namespace policy = gesher::android_connect;

int g_checks = 0;
int g_failures = 0;
// What the last step of a check saw when it went wrong (a WSA error, a
// result), printed with that check's FAIL so a CI log says why.
std::string g_detail;

void Check(const char* what, bool ok) {
  ++g_checks;
  if (!ok) ++g_failures;
  if (ok || g_detail.empty()) std::printf("%s: %s\n", what, ok ? "ok" : "FAIL");
  else std::printf("%s: FAIL (%s)\n", what, g_detail.c_str());
  g_detail.clear();
  std::fflush(stdout);
}

void Detail(const std::string& text) {
  if (!g_detail.empty()) g_detail += "; ";
  g_detail += text;
}

// A note for the log that is not a check.
void Note(const std::string& text) {
  std::printf("note: %s\n", text.c_str());
  std::fflush(stdout);
}

// Whether `got` is `want`; if not, the detail names the call and its result.
bool Is(int got, int want, const char* call) {
  if (got != want) Detail(std::string(call) + " returned " + std::to_string(got) + ", not " + std::to_string(want));
  return got == want;
}
bool Is(const std::string& got, const std::string& want, const char* call) {
  if (got != want) Detail(std::string(call) + " gave \"" + got + "\"");
  return got == want;
}

// A native Winsock call's result: true on success, else the detail has its
// WSA error.
bool Native(bool ok, const char* call) {
  if (!ok) Detail(std::string(call) + ": WSA error " + std::to_string(WSAGetLastError()));
  return ok;
}

policy::SecurityContext App(uint32_t uid, uint16_t target_sdk) {
  return names::ContextOf(names::Caller::kApplication, uid, policy::LaunchPolicy{policy::AppClass::kOrdinary, target_sdk});
}

constexpr uint32_t kUidA = 10061, kUidB = 10062, kUidLegacyA = 10063, kUidLegacyB = 10064;
const policy::SecurityContext kAppA = App(kUidA, 34);
const policy::SecurityContext kAppB = App(kUidB, 34);
const policy::SecurityContext kLegacyA = App(kUidLegacyA, 25);
const policy::SecurityContext kLegacyB = App(kUidLegacyB, 25);

// An application's socket, as gesher-base keeps one: after the broker's
// bind or connect it takes a new handle (Adopt) and keeps the one it had
// open until it closes the socket, then closes that one first (winsock.cc
// Close, socket.cc AdoptBrokeredSocket).
struct Socket {
  SOCKET value = INVALID_SOCKET;
  SOCKET superseded = INVALID_SOCKET;
  bool nonblocking = false;
  Socket() = default;
  explicit Socket(SOCKET socket) : value(socket) {}
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  ~Socket() { Close(); }
  void Close() {
    if (superseded != INVALID_SOCKET) closesocket(superseded);
    if (value != INVALID_SOCKET) closesocket(value);
    value = superseded = INVALID_SOCKET;
  }
  bool valid() const { return value != INVALID_SOCKET; }
};

SOCKET NewUnix() { return socket(AF_UNIX, SOCK_STREAM, 0); }

bool SetNonblocking(Socket& socket, bool on) {
  u_long mode = on ? 1 : 0;
  socket.nonblocking = on;
  return ioctlsocket(socket.value, FIONBIO, &mode) == 0;
}

// What gesher-base does once the broker bound or connected the socket: a
// handle whose Winsock context is the socket's as it is now
// (abstract_handle.h CurrentHandle, with gesher-base's socket flags and the
// socket's blocking mode) takes the old one's place.
bool Adopt(Socket& socket) {
  const SOCKET current = native::CurrentHandle(socket.value, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT,
                                               socket.nonblocking);
  if (current == INVALID_SOCKET) {
    Detail("CurrentHandle: WSA error " + std::to_string(WSAGetLastError()));
    return false;
  }
  if (socket.superseded != INVALID_SOCKET) closesocket(socket.superseded);
  socket.superseded = socket.value;
  socket.value = current;
  return true;
}

// The broker's own duplicate of a socket, as binderd makes it from the
// application's process (here this one).
HANDLE Copy(SOCKET socket) {
  HANDLE copy = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(socket), GetCurrentProcess(), &copy, 0, FALSE,
                       DUPLICATE_SAME_ACCESS)) return nullptr;
  return copy;
}

// The broker's connect alone: the application's handle is left as it was.
int ConnectRaw(native::Table& table, SOCKET socket, const std::string& name, const policy::SecurityContext& client) {
  HANDLE copy = Copy(socket);
  const int result = table.Connect(copy, name, client);
  native::CloseCopy(copy);
  return result;
}

// kAbstractUnix's bind and connect as gesher-base makes them: the broker's
// call through its own duplicate, then, on success, the application's new
// handle (Adopt). A handle that cannot be made fails the call (1).
int Bind(native::Table& table, Socket& socket, const std::string& name, const policy::SecurityContext& owner,
         uint32_t uid, native::Full* full = nullptr) {
  const int result = table.Bind(Copy(socket.value), name, owner, uid, full);
  return result == 0 && !Adopt(socket) ? 1 : result;
}

int Connect(native::Table& table, Socket& socket, const std::string& name, const policy::SecurityContext& client) {
  const int result = ConnectRaw(table, socket.value, name, client);
  return result == 0 && !Adopt(socket) ? 1 : result;
}

std::string Name(native::Table& table, SOCKET socket, bool peer) {
  HANDLE copy = Copy(socket);
  std::string name;
  const int result = table.Name(copy, peer, &name);
  native::CloseCopy(copy);
  return result == 0 ? name : std::string("<") + std::to_string(result) + ">";
}

std::string NativeName(SOCKET socket, bool peer = false) {
  SOCKADDR_UN address{};
  int size = sizeof(address);
  const auto query = peer ? getpeername : getsockname;
  if (!Native(query(socket, reinterpret_cast<sockaddr*>(&address), &size) == 0, peer ? "getpeername" : "getsockname"))
    return {};
  return std::string(address.sun_path, strnlen(address.sun_path, sizeof(address.sun_path)));
}

// The native name another handle of the same socket reports, as the broker
// sees it through its own duplicate.
std::string DuplicateNativeName(SOCKET socket) {
  HANDLE copy = Copy(socket);
  SOCKADDR_UN address{};
  int size = sizeof(address);
  std::string name;
  if (getsockname(reinterpret_cast<SOCKET>(copy), reinterpret_cast<sockaddr*>(&address), &size) == 0) {
    name = std::string(address.sun_path, strnlen(address.sun_path, sizeof(address.sun_path)));
  } else {
    name = "<WSA error " + std::to_string(WSAGetLastError()) + ">";
  }
  native::CloseCopy(copy);
  return name;
}

bool Exchange(SOCKET from, SOCKET to, const char* bytes) {
  const int length = static_cast<int>(std::strlen(bytes));
  char received[16] = {};
  return Native(send(from, bytes, length, 0) == length, "send") &&
         Native(recv(to, received, length, MSG_WAITALL) == length, "recv") &&
         std::memcmp(received, bytes, static_cast<size_t>(length)) == 0;
}

// This process's account, as the broker's (TokenUser).
std::vector<uint8_t> SelfSid() {
  std::vector<uint8_t> user(512);
  HANDLE token = nullptr;
  DWORD size = 0;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
  const BOOL ok = GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &size);
  CloseHandle(token);
  if (!ok) return {};
  const PSID sid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
  std::vector<uint8_t> copy(GetLengthSid(sid));
  CopySid(static_cast<DWORD>(copy.size()), copy.data(), sid);
  return copy;
}

std::string SidText(PSID sid) {
  char* text = nullptr;
  if (!ConvertSidToStringSidA(sid, &text)) return {};
  std::string result(text);
  LocalFree(text);
  return result;
}

// Creates `path` with the security descriptor `sddl` ("" for the default,
// inherited from its parent).
bool MakeDirectory(const std::string& path, const std::string& sddl) {
  if (sddl.empty()) return CreateDirectoryA(path.c_str(), nullptr) != FALSE;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
    return false;
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
  const bool made = CreateDirectoryA(path.c_str(), &attributes) != FALSE;
  LocalFree(descriptor);
  return made;
}

// SecurityProblem of the descriptor `sddl`, for this process as the broker.
const char* SecurityProblemOf(const std::string& sddl, PSID broker) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
    return "<descriptor>";
  PSID owner = nullptr;
  PACL dacl = nullptr;
  BOOL present = FALSE, defaulted = FALSE;
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  GetSecurityDescriptorOwner(descriptor, &owner, &defaulted);
  GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted);
  GetSecurityDescriptorControl(descriptor, &control, &revision);
  const char* problem = transport::SecurityProblem(owner, present ? dacl : nullptr, control, broker);
  LocalFree(descriptor);
  return problem;
}

// The broker's own directory: owned by its account (the session's is
// SYSTEM's), a protected DACL of the account and SYSTEM, inherited by the
// transports.
std::string BrokerDirectorySddl(const std::string& self) {
  return "O:" + self + "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + self + ")";
}

void TestDirectory(const std::string& prefix, const std::string& directory, const std::string& scratch) {
  Check("the transport directory serves and fits sun_path",
        !prefix.empty() && transport::Fits(directory.size()) && prefix.size() + native::kLeafDigits < 108);
  const char* reason = nullptr;
  Check("preparing the prefix again keeps it", native::TransportPrefix(directory, &reason) == prefix && !reason);

  std::vector<uint8_t> self_bytes = SelfSid();
  const PSID self = self_bytes.data();
  const std::string me = SidText(self);
  Check("the test knows its account", !self_bytes.empty() && !me.empty());

  // A directory that is there already is used only as the session makes it.
  const std::string inherited = scratch + "\\abstract-inherited";
  Check("a directory that inherits its parent's access is refused",
        MakeDirectory(inherited, "") && native::TransportPrefix(inherited, &reason).empty() && reason != nullptr);
  const std::string open = scratch + "\\abstract-users";
  Check("a directory that grants another group is refused",
        MakeDirectory(open, "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;" + me + ")(A;OICI;FRFX;;;BU)") &&
            native::TransportPrefix(open, &reason).empty() && reason != nullptr);
  const std::string package = scratch + "\\abstract-package";
  Check("a directory an AppContainer may open is refused",
        MakeDirectory(package, "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;" + me + ")(A;OICI;FA;;;AC)") &&
            native::TransportPrefix(package, &reason).empty() && reason != nullptr);
  const std::string file = scratch + "\\abstract-file";
  const HANDLE created = CreateFileA(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (created != INVALID_HANDLE_VALUE) CloseHandle(created);
  Check("a file in the directory's place is refused",
        created != INVALID_HANDLE_VALUE && native::TransportPrefix(file, &reason).empty() && reason != nullptr);
  Check("a missing directory is refused",
        native::TransportPrefix(scratch + "\\abstract-missing", &reason).empty() && reason != nullptr);
  const std::string too_long = scratch + "\\" + std::string(transport::kMaxDirectoryBytes, 'x');
  Check("a directory too long for sun_path is refused before it is opened",
        too_long.size() > transport::kMaxDirectoryBytes && native::TransportPrefix(too_long, &reason).empty() &&
            reason != nullptr);

  // Owners: SYSTEM (the session's), Administrators, or the broker; nobody else.
  const std::string dacl = "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + me + ")";
  Check("a SYSTEM-owned directory serves", SecurityProblemOf("O:SY" + dacl, self) == nullptr);
  Check("an Administrators-owned directory serves", SecurityProblemOf("O:BA" + dacl, self) == nullptr);
  Check("the broker's own directory serves", SecurityProblemOf("O:" + me + dacl, self) == nullptr);
  Check("a directory owned by Users is refused", SecurityProblemOf("O:BU" + dacl, self) != nullptr);
  Check("a directory owned by an AppContainer is refused",
        SecurityProblemOf("O:S-1-15-2-1-2-3-4-5-6-7" + dacl, self) != nullptr);
  Check("a directory owned by another account is refused",
        SecurityProblemOf("O:S-1-5-21-1-2-3-1001" + dacl, self) != nullptr);
  Check("an inherited DACL is refused",
        SecurityProblemOf("O:SYD:(A;OICI;FA;;;SY)(A;OICI;FA;;;" + me + ")", self) != nullptr);
  Check("a DACL without the broker is refused", SecurityProblemOf("O:SYD:P(A;OICI;FA;;;SY)", self) != nullptr);
  Check("a deny entry is refused",
        SecurityProblemOf("O:SY" + dacl + "(D;;FA;;;S-1-5-21-1-2-3-1001)", self) != nullptr);
  Check("OWNER RIGHTS limited to READ_CONTROL is accepted, as for every protected root",
        SecurityProblemOf("O:SY" + dacl + "(A;;RC;;;OW)", self) == nullptr);
  Check("OWNER RIGHTS with more is refused", SecurityProblemOf("O:SY" + dacl + "(A;;FA;;;OW)", self) != nullptr);
  Check("no DACL at all is refused", SecurityProblemOf("O:SYD:NO_ACCESS_CONTROL", self) != nullptr);
}

void TestBindConnect(native::Table& table) {
  Socket unbound(NewUnix());
  Check("connect to a name nobody bound is ECONNREFUSED", Connect(table, unbound, "srv", kAppA) == -ECONNREFUSED);

  Socket server(NewUnix());
  Check("bind an abstract name", Bind(table, server, "srv", kAppA, kUidA) == 0);
  const bool named = NativeName(server.value).size() > 2;
  if (!named) Detail("the broker's duplicate reports \"" + DuplicateNativeName(server.value) + "\"");
  Check("the bound socket's native name is a private transport file", named);
  Socket rival(NewUnix());
  Check("another application's bind of the name is EADDRINUSE: one table",
        Bind(table, rival, "srv", kAppB, kUidB) == -EADDRINUSE);
  Check("the same application's second socket gets EADDRINUSE too",
        Bind(table, rival, "srv", kAppA, kUidA) == -EADDRINUSE);
  Check("binding a bound socket again is EINVAL", Bind(table, server, "srv2", kAppA, kUidA) == -EINVAL);
  Check("a name that does not listen refuses an allowed caller",
        Connect(table, unbound, "srv", kAppA) == -ECONNREFUSED);
  Check("a name that does not listen refuses a denied caller before the policy (Linux's order)",
        Connect(table, unbound, "srv", kAppB) == -ECONNREFUSED);

  Check("the application listens natively", Native(listen(server.value, 8) == 0, "listen"));
  Socket denied(NewUnix());
  Check("another application targeting SDK 34 gets EACCES",
        Is(Connect(table, denied, "srv", kAppB), -EACCES, "Connect"));
  Socket client(NewUnix());
  Check("the binding application's process connects", Is(Connect(table, client, "srv", kAppA), 0, "Connect"));
  Socket accepted(accept(server.value, nullptr, nullptr));
  Check("the application accepts natively", Native(accepted.valid(), "accept"));
  Check("bytes cross from the client", accepted.valid() && Exchange(client.value, accepted.value, "ping"));
  Check("bytes cross from the server", accepted.valid() && Exchange(accepted.value, client.value, "pong"));
  Check("the listener's abstract name comes from its native name", Is(Name(table, server.value, false), "srv", "Name"));
  Check("the accepted socket's own name is the listener's", Is(Name(table, accepted.value, false), "srv", "Name"));
  Check("the client's peer name is the abstract name", Is(Name(table, client.value, true), "srv", "Name"));
  const std::string listener_file = NativeName(server.value);
  Check("the client's own handle names its peer natively: the listener's transport",
        !listener_file.empty() && Is(NativeName(client.value, true), listener_file, "getpeername"));
  Check("an unbound socket has no abstract name",
        Is(Name(table, denied.value, false), "<" + std::to_string(-ENOENT) + ">", "Name"));
  Check("a denied socket is left as it was: it connects once allowed",
        Is(Connect(table, denied, "srv", kAppA), 0, "Connect"));
  Check("a connected socket connects again with EISCONN",
        Is(Connect(table, client, "srv", kAppA), -EISCONN, "Connect"));
  Socket second(accept(server.value, nullptr, nullptr));
  Check("the second connection is accepted", Native(second.valid(), "accept"));
  char end[1];
  Check("the client shuts its sending side down natively, and the server reads the end",
        Native(shutdown(client.value, SD_SEND) == 0, "shutdown") && accepted.valid() &&
            Is(recv(accepted.value, end, 1, 0), 0, "recv"));

  const std::string embedded("a\0b", 3);
  Socket first_nul(NewUnix()), prefix_only(NewUnix());
  Check("a name with an embedded NUL binds", Bind(table, first_nul, embedded, kAppA, kUidA) == 0);
  Check("its bytes before the NUL are another name", Bind(table, prefix_only, "a", kAppA, kUidA) == 0);
  Check("the embedded NUL survives the native name",
        Native(listen(first_nul.value, 1) == 0, "listen") && Is(Name(table, first_nul.value, false), embedded, "Name"));
  const std::string longest(107, 'x');
  Socket longest_socket(NewUnix());
  Check("a 107-byte name binds", Bind(table, longest_socket, longest, kAppA, kUidA) == 0);
  Socket too_long(NewUnix());
  Check("a 108-byte name is EINVAL", Bind(table, too_long, std::string(108, 'x'), kAppA, kUidA) == -EINVAL);

  Socket legacy(NewUnix());
  Check("a legacy app (SDK 25) binds",
        Is(Bind(table, legacy, "legacy", kLegacyA, kUidLegacyA), 0, "Bind") &&
            Native(listen(legacy.value, 1) == 0, "listen"));
  Socket legacy_client(NewUnix());
  Check("another legacy app (SDK 25) connects: same domain and level",
        Is(Connect(table, legacy_client, "legacy", kLegacyB), 0, "Connect"));
  Socket modern_client(NewUnix());
  Check("an SDK 34 app cannot connect to it: another domain",
        Is(Connect(table, modern_client, "legacy", kAppA), -EACCES, "Connect"));
}

// The application's new handle keeps what the old one had: the blocking
// mode gesher-base keeps (a non-blocking accept, recv and connect stay
// non-blocking) and the receive timeout, which Winsock keeps per handle.
// The broker's connect of a non-blocking client completes before it
// answers, and the client's new handle knows its peer.
void TestHandleState(native::Table& table) {
  Socket server(NewUnix());
  Check("a non-blocking socket binds",
        SetNonblocking(server, true) && Is(Bind(table, server, "nonblocking", kAppA, kUidA), 0, "Bind"));
  Check("its new handle listens", Native(listen(server.value, 4) == 0, "listen"));
  Socket nothing(accept(server.value, nullptr, nullptr));
  const int pending = nothing.valid() ? 0 : WSAGetLastError();
  Check("and stays non-blocking: accept with nothing waiting is WSAEWOULDBLOCK",
        Is(pending, WSAEWOULDBLOCK, "accept's error"));
  Socket client(NewUnix());
  Check("a non-blocking client connects at once",
        SetNonblocking(client, true) && Is(Connect(table, client, "nonblocking", kAppA), 0, "Connect"));
  const std::string listener_file = NativeName(server.value);
  Check("its new handle names its peer natively",
        !listener_file.empty() && Is(NativeName(client.value, true), listener_file, "getpeername"));
  char byte[1];
  const int empty = recv(client.value, byte, 1, 0) == SOCKET_ERROR ? WSAGetLastError() : 0;
  Check("and stays non-blocking: recv with nothing to read is WSAEWOULDBLOCK", Is(empty, WSAEWOULDBLOCK, "recv's error"));
  WSAPOLLFD ready{server.value, POLLRDNORM, 0};
  Socket accepted;
  if (WSAPoll(&ready, 1, 2000) == 1) accepted.value = accept(server.value, nullptr, nullptr);
  Check("the connection is accepted", Native(accepted.valid(), "accept"));
  WSAPOLLFD readable{accepted.value, POLLRDNORM, 0};
  Check("bytes cross, and the client shuts its sending side down",
        accepted.valid() && Native(send(client.value, "x", 1, 0) == 1, "send") &&
            Native(shutdown(client.value, SD_SEND) == 0, "shutdown") && WSAPoll(&readable, 1, 2000) == 1 &&
            Native(recv(accepted.value, byte, 1, 0) == 1, "recv") && byte[0] == 'x');

  Socket timed(NewUnix());
  const DWORD timeout = 1234;
  DWORD read_back = 0;
  int size = sizeof(read_back);
  Check("a socket with a receive timeout binds",
        setsockopt(timed.value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0 &&
            Is(Bind(table, timed, "timed", kAppA, kUidA), 0, "Bind"));
  Check("its new handle has the timeout",
        Native(getsockopt(timed.value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&read_back), &size) == 0,
               "getsockopt") && Is(static_cast<int>(read_back), static_cast<int>(timeout), "SO_RCVTIMEO"));
}

void TestLifetime(native::Table& table) {
  Socket server(NewUnix());
  Check("bind and listen for the lifetime cases",
        Is(Bind(table, server, "life", kAppA, kUidA), 0, "Bind") &&
            Native(listen(server.value, 4) == 0, "listen"));
  const std::string file = NativeName(server.value);
  // A second handle of the socket, as fork, exec or SCM_RIGHTS leaves in a
  // process: closing the first does not free the name.
  Socket carried(reinterpret_cast<SOCKET>(Copy(server.value)));
  server.Close();
  table.Reap();
  Socket rival(NewUnix());
  Check("a carried socket keeps its name after the binder closes its handle",
        Bind(table, rival, "life", kAppB, kUidB) == -EADDRINUSE);
  Socket client(NewUnix());
  Check("the carried listener still takes connections", Is(Connect(table, client, "life", kAppA), 0, "Connect"));
  Socket accepted(accept(carried.value, nullptr, nullptr));
  Check("and its holder accepts them",
        Native(accepted.valid(), "accept") && Exchange(client.value, accepted.value, "life"));
  carried.Close();
  Socket late(NewUnix());
  Check("after the last handle closes, connect is ECONNREFUSED at once",
        Connect(table, late, "life", kAppA) == -ECONNREFUSED);
  Check("and the name's transport file is gone", GetFileAttributesA(file.c_str()) == INVALID_FILE_ATTRIBUTES);
  Check("the name is free for any caller", Bind(table, rival, "life", kAppB, kUidB) == 0);

  const size_t before = table.Size();
  {
    Socket closed(NewUnix());
    Check("bind a name and close it", Bind(table, closed, "reaped", kAppA, kUidA) == 0);
  }
  table.Reap();
  Check("the collector frees a closed socket's name", table.Size() == before);
  Socket again(NewUnix());
  Check("and the name binds again", Bind(table, again, "reaped", kAppB, kUidB) == 0);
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
  // The broker (the parent) has bound the socket: gesher-base takes a new
  // handle on its reply, as here, before the application listens.
  if (!std::fgets(line, sizeof(line), stdin) || std::strcmp(line, "listen\n") != 0) return 4;
  if (!Adopt(socket_)) {
    std::printf("%s\n", g_detail.c_str());
    std::fflush(stdout);
    return 8;
  }
  if (listen(socket_.value, 4) != 0) {
    // The parent prints this line in place of "listening".
    std::printf("listen: WSA error %d\n", WSAGetLastError());
    std::fflush(stdout);
    return 5;
  }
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
  Check("bind the other process's socket to a name", duplicated && table.Bind(copy, "process", kAppA, kUidA) == 0);
  const bool listening = WriteLine(in_write, "listen\n") && ReadLine(out_read, &line) && line == "listening";
  if (!listening) Detail("the other process says \"" + line + "\"");
  Check("it listens natively once bound", listening);
  Socket client(NewUnix());
  Check("a connect reaches the other process's listener",
        Is(Connect(table, client, "process", kAppA), 0, "Connect"));
  char echo[4] = {};
  Check("the other process accepts and echoes",
        send(client.value, "abcd", 4, 0) == 4 && recv(client.value, echo, 4, MSG_WAITALL) == 4 &&
            std::memcmp(echo, "abcd", 4) == 0 && ReadLine(out_read, &line) && line == "done");
  Check("the client's peer name is the other process's abstract name",
        Name(table, client.value, true) == "process");
  Socket rival(NewUnix());
  Check("the name is held while that process lives",
        Bind(table, rival, "process", kAppB, kUidB) == -EADDRINUSE);
  WriteLine(in_write, "exit\n");
  DWORD code = 1;
  Check("the other process exits",
        WaitForSingleObject(child.hProcess, 10000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.hProcess, &code) &&
            code == 0);
  Socket late(NewUnix());
  Check("the death of the process holding the socket frees the name",
        Connect(table, late, "process", kAppA) == -ECONNREFUSED &&
            Bind(table, rival, "process", kAppB, kUidB) == 0);
  CloseHandle(child.hProcess);
  CloseHandle(child.hThread);
  CloseHandle(out_read);
  CloseHandle(in_write);
}

// Handles that are no socket of the Windows socket driver never reach
// Winsock: ENOTSOCK, and a refused bind closes the broker's duplicate.
void TestForeignHandles(native::Table& table) {
  Socket unix_socket(NewUnix());
  HANDLE copy = Copy(unix_socket.value);
  Check("an AF_UNIX socket is a socket of the Windows socket driver", native::AfdSocket(copy));
  native::CloseCopy(copy);

  HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Check("an event is not a socket", !native::AfdSocket(event));
  Check("binding an event is ENOTSOCK", table.Bind(event, "foreign", kAppA, kUidA) == -ENOTSOCK);
  DWORD flags = 0;
  Check("and the refused handle is closed", !GetHandleInformation(event, &flags));

  HANDLE read_end = nullptr, write_end = nullptr;
  Check("make a pipe", CreatePipe(&read_end, &write_end, nullptr, 0) != FALSE);
  Check("a pipe is not a socket, though it is a pipe-like stream", !native::AfdSocket(write_end));
  Check("binding a pipe is ENOTSOCK", table.Bind(read_end, "foreign", kAppA, kUidA) == -ENOTSOCK);
  Check("connecting a pipe is ENOTSOCK", table.Connect(write_end, "srv", kAppA) == -ENOTSOCK);
  std::string name;
  Check("naming a pipe is ENOTSOCK", table.Name(write_end, false, &name) == -ENOTSOCK);
  CloseHandle(write_end);

  HANDLE process = nullptr;
  DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &process, 0, FALSE,
                  DUPLICATE_SAME_ACCESS);
  Check("binding a process handle is ENOTSOCK", table.Bind(process, "foreign", kAppA, kUidA) == -ENOTSOCK);

  char temporary[MAX_PATH + 1];
  const DWORD length = GetTempPathA(sizeof(temporary), temporary);
  const std::string path = std::string(temporary, length) + "gesher-ant-file-" + std::to_string(GetCurrentProcessId());
  HANDLE file = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_FLAG_DELETE_ON_CLOSE, nullptr);
  Check("a file is not a socket", file != INVALID_HANDLE_VALUE && !native::AfdSocket(file));
  Check("connecting a file is ENOTSOCK", table.Connect(file, "srv", kAppA) == -ENOTSOCK);
  CloseHandle(file);

  Socket inet(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
  HANDLE inet_copy = Copy(inet.value);
  Check("an AF_INET socket is a socket of the driver", inet.valid() && native::AfdSocket(inet_copy));
  native::CloseCopy(inet_copy);
  Check("but not an AF_UNIX stream socket: EOPNOTSUPP",
        Bind(table, inet, "foreign", kAppA, kUidA) == -EOPNOTSUPP);
  Socket free_name(NewUnix());
  Check("no refused handle took the name", Bind(table, free_name, "foreign", kAppA, kUidA) == 0);
}

// A socket that has a native name already (a path, or an accepted socket's
// listener name) cannot bind an abstract one: EINVAL, as Linux's unix_bind
// for a socket with an address.
void TestNamedSockets(native::Table& table, const std::string& scratch) {
  const std::string path = scratch + "\\path.sock";
  SOCKADDR_UN address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  Socket bound(NewUnix());
  Check("bind a socket to a path natively",
        bind(bound.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  Check("a socket bound to a path cannot bind an abstract name: EINVAL",
        Bind(table, bound, "pathname", kAppA, kUidA) == -EINVAL);
  Check("listen on the path", listen(bound.value, 2) == 0);
  Socket client(NewUnix());
  Check("connect to the path natively",
        connect(client.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  Socket accepted(accept(bound.value, nullptr, nullptr));
  Check("an accepted socket (its listener's name) cannot bind an abstract name: EINVAL",
        accepted.valid() && Bind(table, accepted, "pathname", kAppA, kUidA) == -EINVAL);
  Socket fresh(NewUnix());
  Check("the name those binds asked for is still free",
        Bind(table, fresh, "pathname", kAppA, kUidA) == 0);
  bound.Close();
  DeleteFileA(path.c_str());
}

// Notes for the log, not checks: what the application's own handle of a
// socket says after the broker bound or connected the socket through its
// duplicate (ADR 0088: a handle's Winsock provider context can stay unbound
// or unconnected after another handle's bind or connect), and which handles
// see the socket as it is: a new duplicate, WSADuplicateSocket's, and a
// handle refreshed with SO_UPDATE_CONNECT_CONTEXT.
void ProbeHandles(native::Table& table) {
  const auto wsa = [](bool ok) { return ok ? std::string("ok") : "WSA error " + std::to_string(WSAGetLastError()); };
  const auto accepting = [](SOCKET socket) {
    BOOL listening = FALSE;
    int size = sizeof(listening);
    if (getsockopt(socket, SOL_SOCKET, SO_ACCEPTCONN, reinterpret_cast<char*>(&listening), &size) != 0)
      return "WSA error " + std::to_string(WSAGetLastError());
    return std::string(listening ? "listening" : "not listening");
  };
  Socket server(NewUnix());
  HANDLE broker = Copy(server.value);  // kept, as the table keeps its own
  if (table.Bind(Copy(server.value), "probe", kAppA, kUidA) != 0) {
    native::CloseCopy(broker);
    return Note("probe: the broker's bind failed");
  }
  SOCKADDR_UN address{};
  int size = sizeof(address);
  Note("probe: getsockname on the application's handle after the broker's bind: " +
       wsa(getsockname(server.value, reinterpret_cast<sockaddr*>(&address), &size) == 0));
  Note("probe: getsockname on a new duplicate: " + DuplicateNativeName(server.value));
  WSAPROTOCOL_INFOW info{};
  Socket shared;
  if (WSADuplicateSocketW(server.value, GetCurrentProcessId(), &info) == 0) {
    shared.value =
        WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, WSA_FLAG_OVERLAPPED);
  }
  Note("probe: WSADuplicateSocket's handle: " + wsa(shared.valid()));
  if (shared.valid()) {
    size = sizeof(address);
    Note("probe: getsockname on it: " +
         wsa(getsockname(shared.value, reinterpret_cast<sockaddr*>(&address), &size) == 0));
  }
  bool listening = listen(server.value, 4) == 0;
  Note("probe: listen on the application's handle: " + wsa(listening));
  if (!listening && shared.valid()) {
    listening = listen(shared.value, 4) == 0;
    Note("probe: listen on WSADuplicateSocket's handle: " + wsa(listening));
  }
  if (!listening) {
    HANDLE copy = Copy(server.value);
    listening = listen(reinterpret_cast<SOCKET>(copy), 4) == 0;
    Note("probe: listen on a new duplicate: " + wsa(listening));
    native::CloseCopy(copy);
  }
  Note("probe: SO_ACCEPTCONN on the broker's earlier duplicate: " + accepting(reinterpret_cast<SOCKET>(broker)));
  HANDLE now = Copy(server.value);
  Note("probe: SO_ACCEPTCONN on a new duplicate: " + accepting(reinterpret_cast<SOCKET>(now)));
  native::CloseCopy(now);
  native::CloseCopy(broker);
  if (!listening) return;

  Socket client(NewUnix());
  Note("probe: the broker's connect: " + std::to_string(ConnectRaw(table, client.value, "probe", kAppA)));
  // A connection waits once the listener polls readable: no accept below blocks.
  WSAPOLLFD ready{server.value, POLLRDNORM, 0};
  const int polled = WSAPoll(&ready, 1, 2000);
  Note("probe: WSAPoll on the application's handle: " + std::to_string(polled) + ", revents " +
       std::to_string(ready.revents));
  if (polled != 1 || !(ready.revents & POLLRDNORM)) return;
  Socket accepted(accept(server.value, nullptr, nullptr));
  Note("probe: accept on the application's handle: " + wsa(accepted.valid()));
  if (!accepted.valid() && shared.valid()) {
    accepted.value = accept(shared.value, nullptr, nullptr);
    Note("probe: accept on WSADuplicateSocket's handle: " + wsa(accepted.valid()));
  }
  if (!accepted.valid()) {
    HANDLE copy = Copy(server.value);
    accepted.value = accept(reinterpret_cast<SOCKET>(copy), nullptr, nullptr);
    Note("probe: accept on a new duplicate: " + wsa(accepted.valid()));
    native::CloseCopy(copy);
  }
  if (!accepted.valid()) return;
  const DWORD timeout = 2000;  // no probe waits longer
  setsockopt(accepted.value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
  setsockopt(client.value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
  char bytes[4] = {};
  const bool sent = send(client.value, "abcd", 4, 0) == 4;
  Note("probe: send on the client's own handle after the broker's connect: " + wsa(sent));
  if (sent) Note("probe: recv on the accepted socket: " + wsa(recv(accepted.value, bytes, 4, MSG_WAITALL) == 4));
  Note("probe: send on the accepted socket: " + wsa(send(accepted.value, "efgh", 4, 0) == 4));
  Note("probe: recv on the client's own handle: " + wsa(recv(client.value, bytes, 2, 0) == 2));
  WSABUF buffer{2, bytes};
  DWORD received = 0, flags = 0;
  Note("probe: WSARecv on the client's own handle: " +
       wsa(WSARecv(client.value, &buffer, 1, &received, &flags, nullptr, nullptr) == 0 && received == 2));
  size = sizeof(address);
  Note("probe: getpeername on the client's own handle: " +
       wsa(getpeername(client.value, reinterpret_cast<sockaddr*>(&address), &size) == 0));
  Note("probe: SO_UPDATE_CONNECT_CONTEXT on it: " +
       wsa(setsockopt(client.value, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0) == 0));
  size = sizeof(address);
  Note("probe: getpeername after it: " +
       wsa(getpeername(client.value, reinterpret_cast<sockaddr*>(&address), &size) == 0));
}

// Names per UID and per environment (here 3 and 5): ENOMEM, as Linux's bind
// when it cannot take another address; a UID at its limit gets its closed
// names back at once, the environment within the collector's next pass.
void TestLimits(native::Table& table) {
  Socket a[4], b[2], other[2];
  for (Socket& socket_ : a) socket_.value = NewUnix();
  for (Socket& socket_ : b) socket_.value = NewUnix();
  for (Socket& socket_ : other) socket_.value = NewUnix();
  native::Full full = native::Full::kNone;
  bool bound = true;
  for (int i = 0; i < 3; ++i) {
    bound = bound && Bind(table, a[i], "a" + std::to_string(i), kAppA, kUidA) == 0;
  }
  Check("a UID binds up to its limit", bound && table.Count(kUidA) == 3);
  Check("one more is ENOMEM, for the UID",
        Bind(table, a[3], "a3", kAppA, kUidA, &full) == -ENOMEM && full == native::Full::kUid);
  Check("another UID still binds",
        Bind(table, b[0], "b0", kAppB, kUidB) == 0 &&
            Bind(table, b[1], "b1", kAppB, kUidB) == 0);
  Check("a third UID meets the environment's limit: ENOMEM",
        Bind(table, other[0], "c0", kLegacyB, kUidLegacyB, &full) == -ENOMEM &&
            full == native::Full::kEnvironment && table.Size() == 5);
  a[0].Close();
  Check("a UID at its limit gets a closed socket's name back at once",
        Bind(table, a[3], "a3", kAppA, kUidA, &full) == 0 && full == native::Full::kNone &&
            table.Count(kUidA) == 3);
  b[0].Close();
  Check("the environment's closed names wait for the collector",
        Bind(table, other[0], "c0", kLegacyB, kUidLegacyB) == -ENOMEM);
  table.Reap();
  Check("after its pass they bind again",
        Bind(table, other[0], "c0", kLegacyB, kUidLegacyB) == 0 && table.Count(kUidB) == 1 &&
            table.Size() == 5);
  Check("a refused bind took no name",
        Bind(table, other[1], "c1", kLegacyB, kUidLegacyB) == -ENOMEM &&
            table.Count(kUidLegacyB) == 1);
}

std::wstring Wide(const std::string& text) { return std::wstring(text.begin(), text.end()); }

bool Exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// What is still in `directory`, for the log: each entry's path below it and
// its attributes in hex.
std::string Leftovers(const std::string& directory, const std::string& below = "") {
  std::string list;
  WIN32_FIND_DATAA found;
  const HANDLE search = FindFirstFileA((directory + "\\*").c_str(), &found);
  if (search == INVALID_HANDLE_VALUE) return list;
  do {
    const std::string name = found.cFileName;
    if (name == "." || name == "..") continue;
    char attributes[16];
    std::snprintf(attributes, sizeof(attributes), "%lx", static_cast<unsigned long>(found.dwFileAttributes));
    if (!list.empty()) list += ", ";
    list += below + name + " (" + attributes + ")";
    const DWORD kind = found.dwFileAttributes;
    if ((kind & FILE_ATTRIBUTE_DIRECTORY) && !(kind & FILE_ATTRIBUTE_REPARSE_POINT)) {
      const std::string inner = Leftovers(directory + "\\" + name, below + name + "\\");
      if (!inner.empty()) list += ", " + inner;
    }
  } while (FindNextFileA(search, &found));
  FindClose(search);
  return list;
}

bool WriteTestFile(const std::string& path, DWORD attributes = FILE_ATTRIBUTE_NORMAL) {
  const HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, attributes, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  CloseHandle(file);
  return true;
}

// A transport file as the broker leaves one: an AF_UNIX socket's name.
bool MakeTransport(const std::string& path) {
  Socket socket_(NewUnix());
  SOCKADDR_UN address{};
  address.sun_family = AF_UNIX;
  if (!socket_.valid() || path.size() >= sizeof(address.sun_path)) return false;
  std::memcpy(address.sun_path, path.c_str(), path.size());
  return bind(socket_.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 && Exists(path);
}

// A directory junction at `link` to `target`, as an unprivileged account
// can make one (a mount point needs no privilege).
bool MakeJunction(const std::string& link, const std::string& target) {
  if (!CreateDirectoryA(link.c_str(), nullptr)) return false;
  const HANDLE directory = CreateFileA(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (directory == INVALID_HANDLE_VALUE) return false;
  const std::wstring substitute = L"\\??\\" + Wide(target), print = Wide(target);
  const size_t names = (substitute.size() + 1 + print.size() + 1) * sizeof(wchar_t);
  std::vector<BYTE> buffer(8 + 8 + names);
  auto put16 = [&](size_t at, size_t value) {
    const WORD word = static_cast<WORD>(value);
    std::memcpy(buffer.data() + at, &word, sizeof(word));
  };
  const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
  std::memcpy(buffer.data(), &tag, sizeof(tag));
  put16(4, 8 + names);                                          // ReparseDataLength
  put16(8, 0);                                                  // SubstituteNameOffset
  put16(10, substitute.size() * sizeof(wchar_t));               // SubstituteNameLength
  put16(12, (substitute.size() + 1) * sizeof(wchar_t));         // PrintNameOffset
  put16(14, print.size() * sizeof(wchar_t));                    // PrintNameLength
  std::memcpy(buffer.data() + 16, substitute.c_str(), substitute.size() * sizeof(wchar_t));
  std::memcpy(buffer.data() + 16 + (substitute.size() + 1) * sizeof(wchar_t), print.c_str(),
              print.size() * sizeof(wchar_t));
  DWORD returned = 0;
  const BOOL set = DeviceIoControl(directory, FSCTL_SET_REPARSE_POINT, buffer.data(),
                                   static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr);
  CloseHandle(directory);
  return set != FALSE;
}

// abstract_transport_windows.h Remove: what the session does to a transport
// directory it refused. Everything in it goes, links excepted.
void TestRemove(const std::string& scratch) {
  bool link = true;
  const std::string plain = scratch + "\\remove-plain";
  const bool built = MakeDirectory(plain, "") && WriteTestFile(plain + "\\00001234-0123456789abcdef") &&
                     WriteTestFile(plain + "\\read-only", FILE_ATTRIBUTE_READONLY) &&
                     MakeDirectory(plain + "\\New folder", "") && WriteTestFile(plain + "\\New folder\\note.txt") &&
                     MakeDirectory(plain + "\\New folder\\deeper", "") && MakeTransport(plain + "\\t");
  Check("a refused directory with transports, files and folders is built", built);
  const char* stage = nullptr;
  const DWORD removed = transport::Remove(Wide(plain), &link, &stage);
  if (removed != ERROR_SUCCESS || link || Exists(plain)) {
    Detail("Remove returned " + std::to_string(removed) + (stage ? std::string(" at ") + stage : std::string()) +
           (link ? ", a link" : "") + ", left [" + Leftovers(plain) + "]");
  }
  Check("it is removed with everything in it", removed == ERROR_SUCCESS && !link && !Exists(plain));
  Check("a directory that is not there is nothing to remove",
        transport::Remove(Wide(scratch + "\\remove-missing"), &link) == ERROR_SUCCESS && !link);
  // Each kind of entry alone: a failure names the one a removal stops at.
  const auto alone = [&](const char* what, const std::string& path, bool made) {
    bool alone_link = false;
    const char* alone_stage = nullptr;
    const DWORD status = made ? transport::Remove(Wide(path), &alone_link, &alone_stage) : ERROR_INVALID_DATA;
    const bool removed_alone = made && status == ERROR_SUCCESS && !alone_link && !Exists(path);
    if (!removed_alone) {
      Detail(std::string(made ? "" : "not built; ") + "Remove returned " + std::to_string(status) +
             (alone_stage ? std::string(" at ") + alone_stage : std::string()) + (alone_link ? ", a link" : "") +
             (Exists(path) ? ", left [" + Leftovers(path) + "]" : ""));
    }
    Check(what, removed_alone);
  };
  const std::string only_transport = scratch + "\\remove-only-transport";
  alone("a directory with a transport alone is removed", only_transport, MakeDirectory(only_transport, "") && MakeTransport(only_transport + "\\t"));
  const std::string only_read_only = scratch + "\\remove-only-read-only";
  alone("a directory with a read-only file alone is removed", only_read_only,
        MakeDirectory(only_read_only, "") && WriteTestFile(only_read_only + "\\r", FILE_ATTRIBUTE_READONLY));
  const std::string only_folders = scratch + "\\remove-only-folders";
  alone("a directory with nested folders alone is removed", only_folders,
        MakeDirectory(only_folders, "") && MakeDirectory(only_folders + "\\a", "") &&
            WriteTestFile(only_folders + "\\a\\f") && MakeDirectory(only_folders + "\\a\\b", ""));
  const std::string file = scratch + "\\remove-file";
  Check("a file in the directory's place is removed",
        WriteTestFile(file) && transport::Remove(Wide(file), &link) == ERROR_SUCCESS && !link && !Exists(file));

  const std::string target = scratch + "\\remove-target";
  const std::string kept = target + "\\keep.txt";
  Check("a target outside the directory is built", MakeDirectory(target, "") && WriteTestFile(kept));
  const std::string junction_in = scratch + "\\remove-junction-in";
  Check("a junction in the directory stops the removal, and its target is kept",
        MakeDirectory(junction_in, "") && MakeJunction(junction_in + "\\j", target) &&
            transport::Remove(Wide(junction_in), &link) != ERROR_SUCCESS && link && Exists(kept) &&
            Exists(junction_in + "\\j"));
  const std::string junction_at = scratch + "\\remove-junction-at";
  Check("a junction at the directory's path stops the removal, and its target is kept",
        MakeJunction(junction_at, target) && transport::Remove(Wide(junction_at), &link) != ERROR_SUCCESS && link &&
            Exists(kept) && Exists(junction_at));
  const std::string hard = scratch + "\\remove-hard-link";
  Check("a hard link to a file outside stops the removal, and the file is kept",
        MakeDirectory(hard, "") && CreateHardLinkA((hard + "\\h").c_str(), kept.c_str(), nullptr) &&
            transport::Remove(Wide(hard), &link) != ERROR_SUCCESS && link && Exists(kept));
  RemoveDirectoryA((junction_in + "\\j").c_str());
  RemoveDirectoryA(junction_in.c_str());
  RemoveDirectoryA(junction_at.c_str());
}

// abstract_transport.h PrepareDirectory with this file's directories, as the
// session prepares its own: made with the protected root's descriptor (owned
// by this account here), then checked as binderd checks it.
void TestPrepare(const std::string& scratch) {
  std::vector<uint8_t> self_bytes = SelfSid();
  const PSID self = self_bytes.data();
  const std::string me = SidText(self);
  const std::string path = scratch + "\\abstract-fedcba9876543210";
  int makes = 0;
  const auto make = [&](bool, const char** stage) -> unsigned long {
    ++makes;
    *stage = "data.abstract-transport.validate";
    if (!MakeDirectory(path, BrokerDirectorySddl(me)) && GetLastError() != ERROR_ALREADY_EXISTS) return GetLastError();
    *stage = "data.abstract-transport.verify";
    return transport::Problem(Wide(path), self) ? ERROR_ACCESS_DENIED : ERROR_SUCCESS;
  };
  const auto remove = [&](bool* link) -> unsigned long { return transport::Remove(Wide(path), link); };

  // Explorer's Continue: one more entry, for another trustee, and a file the
  // desktop user left in it.
  Check("a directory with Explorer's extra entry is built",
        MakeDirectory(path, BrokerDirectorySddl(me) + "(A;OICI;FA;;;BU)") && WriteTestFile(path + "\\desktop.ini") &&
            transport::Problem(Wide(path), self) != nullptr);
  auto result = transport::PrepareDirectory(make, remove);
  Check("it is removed and made again, and then serves",
        result.available && result.recreated && makes == 2 &&
            std::string(result.refused_stage) == "data.abstract-transport.verify" &&
            transport::Problem(Wide(path), self) == nullptr && !Exists(path + "\\desktop.ini"));
  const char* reason = nullptr;
  Check("binderd takes the directory made again", !native::TransportPrefix(path, &reason).empty() && !reason);
  makes = 0;
  result = transport::PrepareDirectory(make, remove);
  Check("a directory that serves is used as it is", result.available && !result.recreated && makes == 1);

  // A junction in the directory's place: unavailable, nothing followed.
  bool link = false;
  Check("the directory is removed for the next case", transport::Remove(Wide(path), &link) == ERROR_SUCCESS);
  const std::string target = scratch + "\\prepare-target";
  Check("a junction to another directory takes its place",
        MakeDirectory(target, "") && WriteTestFile(target + "\\keep.txt") && MakeJunction(path, target));
  makes = 0;
  result = transport::PrepareDirectory(make, remove);
  Check("a link makes the names unavailable, and its target is kept as it was",
        !result.available && !result.recreated && makes == 1 &&
            std::string(result.unavailable_stage) == transport::kLinkStage && Exists(target + "\\keep.txt"));
  RemoveDirectoryA(path.c_str());
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc == 2 && std::wcscmp(argv[1], L"--child") == 0) return Child();
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    std::printf("FAIL  WSAStartup\n");
    return 1;
  }
  // As the protected session prepares it, but owned by this account, which
  // cannot make SYSTEM an owner: a scratch parent, then the environment's
  // abstract-<hash> directory in it.
  char temporary[MAX_PATH + 1];
  const DWORD length = GetTempPathA(sizeof(temporary), temporary);
  const std::string scratch =
      std::string(temporary, length) + "gesher-ant-" + std::to_string(GetCurrentProcessId());
  CreateDirectoryA(scratch.c_str(), nullptr);
  const std::wstring wide_scratch(scratch.begin(), scratch.end());
  const std::wstring wide_directory = transport::Directory(wide_scratch, L"0123456789abcdef");
  std::string directory;
  for (const wchar_t c : wide_directory) directory.push_back(static_cast<char>(c));
  std::vector<uint8_t> self = SelfSid();
  MakeDirectory(directory, BrokerDirectorySddl(SidText(self.data())));
  const char* reason = nullptr;
  const std::string prefix = native::TransportPrefix(directory, &reason);
  if (reason) std::printf("transport directory refused: %s\n", reason);
  TestDirectory(prefix, directory, scratch);
  {
    native::Table unavailable{std::string()};
    Socket socket_(NewUnix());
    Check("without a transport directory, bind is EOPNOTSUPP",
          unavailable.Bind(Copy(socket_.value), "x", kAppA, kUidA) == -EOPNOTSUPP);
  }
  {
    native::Table table(prefix);
    TestBindConnect(table);
    TestHandleState(table);
    TestLifetime(table);
    TestOtherProcess(table);
    TestForeignHandles(table);
    TestNamedSockets(table, scratch);
    ProbeHandles(table);
  }
  {
    native::Table limited(prefix, native::Limits{3, 5});
    TestLimits(limited);
  }
  TestRemove(scratch);
  TestPrepare(scratch);
  WIN32_FIND_DATAA found;
  HANDLE search = FindFirstFileA((directory + "\\*-*").c_str(), &found);
  const bool empty = search == INVALID_HANDLE_VALUE;
  if (search != INVALID_HANDLE_VALUE) FindClose(search);
  Check("no transport file is left once the table is gone", empty);
  std::printf("abstract AF_UNIX (protected broker): %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
