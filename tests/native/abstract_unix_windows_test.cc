// Windows host test of the abstract AF_UNIX namespace of processes no broker
// serves (abstract_unix.cc, abstract_names.h kStandalone,
// issue #733) over real Winsock AF_UNIX sockets: bind/listen/connect/accept
// on an abstract name, the name's public form, embedded NULs, EADDRINUSE,
// ECONNREFUSED, rebinding after close with nothing left behind, a killed
// owner's leftovers and a connection from a second process.
//
//   cl /nologo /std:c++17 /EHsc /W4 /WX /D_WIN32_WINNT=0x0A00 /DNOMINMAX
//      tests\native\abstract_unix_windows_test.cc compat\posix\src\abstract_unix.cc
//      /Fe:abstract-unix-test.exe ws2_32.lib bcrypt.lib
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#include "../../compat/posix/src/abstract_unix.h"

namespace abstract_unix = gesher::abstract_unix;
using abstract_unix::Status;

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(const char* what, bool ok) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("%s: %s\n", what, ok ? "ok" : "FAIL");
  std::fflush(stdout);
}

// A socket closed when it goes out of scope.
class Socket {
 public:
  Socket() : handle_(socket(AF_UNIX, SOCK_STREAM, 0)) {}
  explicit Socket(SOCKET handle) : handle_(handle) {}
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  ~Socket() { Close(); }
  SOCKET get() const { return handle_; }
  bool valid() const { return handle_ != INVALID_SOCKET; }
  void Close() {
    if (valid()) closesocket(handle_);
    handle_ = INVALID_SOCKET;
  }

 private:
  SOCKET handle_;
};

SOCKADDR_UN NativeAddress(const abstract_unix::Target& target) {
  SOCKADDR_UN address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, target.address.data(), target.address.size());
  return address;
}

int Bind(const Socket& socket, const abstract_unix::Target& target) {
  const SOCKADDR_UN address = NativeAddress(target);
  return bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0
             ? 0 : WSAGetLastError();
}

int Connect(const Socket& socket, const abstract_unix::Target& target) {
  const SOCKADDR_UN address = NativeAddress(target);
  return connect(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0
             ? 0 : WSAGetLastError();
}

bool Exists(const std::wstring& file) {
  return GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES;
}

abstract_unix::Target Locate(const abstract_unix::Scope& scope, std::string_view name) {
  abstract_unix::Target target;
  DWORD error = 0;
  if (abstract_unix::Locate(scope, name, &target, &error) != Status::kOk) {
    std::printf("Locate failed: error %lu\n", error);
  }
  return target;
}

// A bound, listening abstract name.
struct Listener {
  std::unique_ptr<abstract_unix::Binding> binding;
  Socket socket;
};

Status Listen(const abstract_unix::Target& target, Listener* listener) {
  DWORD error = 0;
  const Status reserved = abstract_unix::Binding::Reserve(target, &listener->binding, &error);
  if (reserved != Status::kOk) return reserved;
  if (Bind(listener->socket, target) != 0 || listen(listener->socket.get(), 4) != 0) return Status::kFailed;
  listener->binding->MarkBound();
  return Status::kOk;
}

// Command-line names are hex so that embedded NULs survive.
std::string Hex(std::string_view bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string text;
  for (char raw : bytes) {
    const auto c = static_cast<unsigned char>(raw);
    text += kDigits[c >> 4];
    text += kDigits[c & 15];
  }
  return text;
}

std::string Unhex(std::wstring_view text) {
  auto value = [](wchar_t c) { return c <= L'9' ? c - L'0' : c - L'a' + 10; };
  std::string bytes;
  for (size_t i = 0; i + 1 < text.size(); i += 2) {
    bytes += static_cast<char>(value(text[i]) * 16 + value(text[i + 1]));
  }
  return bytes;
}

abstract_unix::Scope TestScope(const std::wstring& directory) {
  return abstract_unix::ScopeFor(directory, L"C:\\GesherTest\\data");
}

// Child: bind and listen on the name, report it, then wait to be killed.
int HoldName(const std::wstring& directory, const std::string& name) {
  Listener listener;
  if (Listen(Locate(TestScope(directory), name), &listener) != Status::kOk) return 2;
  std::printf("listening\n");
  std::fflush(stdout);
  Sleep(INFINITE);
  return 0;
}

// Child: connect to the name and send one message.
int ConnectAndSend(const std::wstring& directory, const std::string& name) {
  const abstract_unix::Target target = Locate(TestScope(directory), name);
  DWORD error = 0;
  if (abstract_unix::FindListener(target, &error) != Status::kOk) return 3;
  Socket socket;
  if (Connect(socket, target) != 0) return 4;
  static constexpr char kMessage[] = "from-child";
  return send(socket.get(), kMessage, sizeof(kMessage), 0) == sizeof(kMessage) ? 0 : 5;
}

struct Child {
  PROCESS_INFORMATION process{};
  HANDLE output = nullptr;  // the child's stdout, read end
};

bool StartChild(const std::wstring& mode, const std::wstring& directory, std::string_view name, Child* child) {
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring hex;
  for (char c : Hex(name)) hex += static_cast<wchar_t>(c);
  std::wstring command = L"\"" + std::wstring(self) + L"\" " + mode + L" \"" + directory + L"\" " + hex;
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE write_end = nullptr;
  if (!CreatePipe(&child->output, &write_end, &inherit, 0)) return false;
  SetHandleInformation(child->output, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = write_end;
  startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                      &startup, &child->process);
  CloseHandle(write_end);
  return started != FALSE;
}

void EndChild(Child* child) {
  if (child->process.hProcess) {
    CloseHandle(child->process.hProcess);
    CloseHandle(child->process.hThread);
  }
  if (child->output) CloseHandle(child->output);
  *child = {};
}

bool ReadLine(HANDLE output, std::string* line) {
  char c;
  DWORD read = 0;
  line->clear();
  while (ReadFile(output, &c, 1, &read, nullptr) && read == 1) {
    if (c == '\n') return true;
    // The child's stdout is a text-mode pipe: its "\n" arrives as "\r\n".
    if (c != '\r') *line += c;
  }
  return false;
}

DWORD WaitExit(const Child& child) {
  DWORD code = STILL_ACTIVE;
  if (WaitForSingleObject(child.process.hProcess, 10000) == WAIT_OBJECT_0) {
    GetExitCodeProcess(child.process.hProcess, &code);
  }
  return code;
}

void TestNames(const abstract_unix::Scope& scope, const std::wstring& directory) {
  const std::string embedded("a\0b", 3);
  const std::string public_name = abstract_unix::PublicName(embedded);
  Check("public name is a NUL then the name, embedded NUL kept",
        public_name.size() == 4 && public_name[0] == '\0' && public_name.compare(1, 3, embedded) == 0);
  Check("public name of an empty name is the NUL alone", abstract_unix::PublicName("").size() == 1);
  Check("Linux address length of \"\\0a\\0b\" is sizeof(sa_family_t) + 4",
        sizeof(ADDRESS_FAMILY) + public_name.size() == 6);

  const auto first = Locate(scope, embedded);
  Check("a name maps to the same file every time", !first.file.empty() && first.file == Locate(scope, embedded).file);
  Check("bytes after an embedded NUL are part of the name", first.file != Locate(scope, std::string("a\0c", 3)).file);
  Check("a name and its prefix before a NUL differ", first.file != Locate(scope, "a").file);
  const auto other_scope = abstract_unix::ScopeFor(directory, L"C:\\GesherTest\\other-data");
  Check("a standalone run on another data root has another file for the same name",
        first.file != Locate(other_scope, embedded).file);
  const auto same_scope = abstract_unix::ScopeFor(directory, L"C:\\GesherTest\\data");
  Check("standalone processes on one data root share the name's file, with no application identity",
        first.file == Locate(same_scope, embedded).file);
  Check("the hidden path fits sun_path", first.address.size() < sizeof(SOCKADDR_UN::sun_path));
  Check("the hidden file is in the scope's directory", first.file.compare(0, directory.size(), directory) == 0);

  const std::string longest(abstract_unix::kMaxNameBytes, 'x');
  Check("the longest abstract name has a hidden path too", !Locate(scope, longest).file.empty());
  abstract_unix::Target target;
  DWORD error = 0;
  const abstract_unix::Scope too_deep{L"C:\\" + std::wstring(120, L'd'), "k"};
  Check("a directory too long for sun_path is ENAMETOOLONG, not truncated",
        abstract_unix::Locate(too_deep, "x", &target, &error) == Status::kTooLong);
}

void TestRoundTrip(const abstract_unix::Scope& scope) {
  const std::string name("gesher\0devtools_remote", 22);
  const auto target = Locate(scope, name);
  DWORD error = 0;
  Check("connect to a name nobody bound is ECONNREFUSED",
        abstract_unix::FindListener(target, &error) == Status::kNoListener);

  auto listener = std::make_unique<Listener>();
  Check("bind and listen on an abstract name", Listen(target, listener.get()) == Status::kOk);
  Check("the name is found while bound", abstract_unix::FindListener(target, &error) == Status::kOk);

  Listener second;
  Check("binding a bound name is EADDRINUSE", Listen(target, &second) == Status::kInUse);

  Socket client;
  Check("connect to the bound name", Connect(client, target) == 0);
  Socket accepted(accept(listener->socket.get(), nullptr, nullptr));
  Check("accept the connection", accepted.valid());
  char buffer[8] = {};
  Check("bytes cross the connection", send(client.get(), "ping", 5, 0) == 5 &&
                                          recv(accepted.get(), buffer, sizeof(buffer), 0) == 5 &&
                                          std::strcmp(buffer, "ping") == 0);

  listener.reset();
  Check("closing the bound socket leaves no socket file", !Exists(target.file));
  Check("closing the bound socket leaves no lock file", !Exists(target.file + L".lock"));
  Check("after close the name refuses connections", abstract_unix::FindListener(target, &error) == Status::kNoListener);

  Listener again;
  Check("the name can be bound again after close", Listen(target, &again) == Status::kOk);
}

void TestKilledOwner(const abstract_unix::Scope& scope, const std::wstring& directory) {
  const std::string name = "killed-owner";
  const auto target = Locate(scope, name);
  Child child;
  std::string line;
  const bool listening = StartChild(L"--hold", directory, name, &child) && ReadLine(child.output, &line) &&
                         line == "listening";
  Check("a second process binds the name", listening);
  {
    Listener rival;
    Check("the live owner's name is EADDRINUSE here", Listen(target, &rival) == Status::kInUse);
  }
  TerminateProcess(child.process.hProcess, 9);
  WaitForSingleObject(child.process.hProcess, 10000);
  EndChild(&child);
  Check("the killed owner left its socket file", Exists(target.file));
  Socket client;
  Check("connect to the killed owner's leftover is refused", Connect(client, target) == WSAECONNREFUSED);
  Listener heir;
  Check("the killed owner's name is free to bind", Listen(target, &heir) == Status::kOk);
}

void TestSecondProcess(const abstract_unix::Scope& scope, const std::wstring& directory) {
  const std::string name("cross\0process", 13);
  Listener listener;
  Check("bind the name for a second process", Listen(Locate(scope, name), &listener) == Status::kOk);
  Child child;
  Check("start the connecting process", StartChild(L"--connect", directory, name, &child));
  Socket accepted(accept(listener.socket.get(), nullptr, nullptr));
  char buffer[16] = {};
  Check("a second process connects to the name", accepted.valid() &&
                                                    recv(accepted.get(), buffer, sizeof(buffer), 0) == 11 &&
                                                    std::strcmp(buffer, "from-child") == 0);
  Check("the connecting process succeeded", WaitExit(child) == 0);
  EndChild(&child);
}

std::wstring NewTestDirectory() {
  wchar_t base[MAX_PATH];
  GetTempPathW(MAX_PATH, base);
  std::wstring directory = std::wstring(base) + L"gesher-abstract-" + std::to_wstring(GetCurrentProcessId());
  CreateDirectoryW(directory.c_str(), nullptr);
  return directory;
}

bool DirectoryIsEmpty(const std::wstring& directory) {
  WIN32_FIND_DATAW found;
  HANDLE search = FindFirstFileW((directory + L"\\*").c_str(), &found);
  if (search == INVALID_HANDLE_VALUE) return true;
  bool empty = true;
  do {
    if (std::wcscmp(found.cFileName, L".") != 0 && std::wcscmp(found.cFileName, L"..") != 0) empty = false;
  } while (FindNextFileW(search, &found));
  FindClose(search);
  return empty;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
  if (argc == 4 && std::wcscmp(argv[1], L"--hold") == 0) return HoldName(argv[2], Unhex(argv[3]));
  if (argc == 4 && std::wcscmp(argv[1], L"--connect") == 0) return ConnectAndSend(argv[2], Unhex(argv[3]));

  const std::wstring directory = NewTestDirectory();
  const abstract_unix::Scope scope = TestScope(directory);
  TestNames(scope, directory);
  TestRoundTrip(scope);
  TestKilledOwner(scope, directory);
  TestSecondProcess(scope, directory);
  Check("every bound name is gone from disk once closed", DirectoryIsEmpty(directory));
  RemoveDirectoryW(directory.c_str());

  std::printf("abstract AF_UNIX: %d checks, %d failures\n", g_checks, g_failures);
  WSACleanup();
  return g_failures == 0 ? 0 : 1;
}
