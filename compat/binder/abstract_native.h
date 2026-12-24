// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The protected runtime's abstract AF_UNIX namespace (#733): the one name
// table of the environment, held by its broker, for the applications' own
// native Winsock AF_UNIX stream sockets.
//
// The protected runtime has no managed AF_UNIX sockets (unix_rights.cc's
// ManagedUnixAvailable is false there), so the unprotected broker's managed
// bind and connect (binderd ManagedBind, ResolveAbstractTarget) cannot carry
// a name there. Here the broker gets its own duplicate of the caller's socket
// (binderd ServeAbstractUnix duplicates it from the exact authenticated
// process), makes sure it is a socket of the Windows socket driver before
// Winsock sees it (AfdSocket: a pipe, file or any other handle is ENOTSOCK),
// and:
//
//   bind     takes the name in the table (abstract_names.h: EADDRINUSE for
//            every caller) and binds the socket natively to a transport file
//            of its own, in the environment's transport directory, which
//            only SYSTEM, Administrators and the broker's account can open
//            (abstract_transport.h, TransportPrefix). No application can open
//            or connect to that file, and no path ever comes from the guest.
//            A UID holds at most kNamesPerUid names and the environment
//            kNamesPerEnvironment (ENOMEM, as Linux's bind when it cannot
//            take another address).
//   connect  resolves the name in Linux's order (no name or no listener:
//            ECONNREFUSED), then asks Android's connect policy (EACCES), and
//            only then connects the client's socket to the transport itself.
//
// The application listens, accepts, sends and receives on its own socket
// natively. A name belongs to the bound socket, not to the process that bound
// it: the table keeps the broker's duplicate, and the name is free once no
// other process holds the socket (LastHandle), whether it was closed,
// carried through fork or exec, sent with SCM_RIGHTS or left by a process
// that died; then the duplicate is closed and the file deleted. An unknown
// handle count keeps the name.
//
// Win32 only, header-only: binderd and a Windows host test include it
// unchanged (cl /std:c++17 /W4 /WX, and llvm-mingw -Werror).

#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "abstract_names.h"
#include "abstract_transport.h"
#include "abstract_transport_windows.h"

namespace gesher::abstract_native {

namespace names = gesher::abstract_names;
namespace policy = gesher::android_connect;

// sun_path, NUL included.
inline constexpr size_t kPathBytes = abstract_transport::kPathBytes;
// Random hexadecimal digits of a transport file's leaf.
inline constexpr size_t kLeafDigits = abstract_transport::kLeafDigits;
// Names one UID may hold at once, as kLocalEndpointLimit bounds an
// installation's local loopback lanes (loopback_relay.h), and names the
// environment may hold.
inline constexpr size_t kNamesPerUid = 64;
inline constexpr size_t kNamesPerEnvironment = 1024;
// How long a connect waits for a non-blocking socket's native connect.
inline constexpr DWORD kConnectWaitMs = 5000;

// Linux's errno for a Winsock error, negated (0 for none).
inline int WsaErrno(int error) {
  switch (error) {
    case 0: return 0;
    case WSAEINTR: return -EINTR;
    case WSAEBADF: case WSAENOTSOCK: return -ENOTSOCK;
    case WSAEACCES: return -EACCES;
    case WSAEFAULT: return -EFAULT;
    case WSAEINVAL: return -EINVAL;
    case WSAEMFILE: return -EMFILE;
    case WSAEWOULDBLOCK: return -EAGAIN;
    case WSAEINPROGRESS: return -EINPROGRESS;
    case WSAEALREADY: return -EALREADY;
    case WSAEOPNOTSUPP: return -EOPNOTSUPP;
    case WSAEADDRINUSE: return -EADDRINUSE;
    case WSAEADDRNOTAVAIL: return -EADDRNOTAVAIL;
    case WSAECONNABORTED: return -ECONNABORTED;
    case WSAECONNRESET: return -ECONNRESET;
    case WSAENOBUFS: return -ENOBUFS;
    case WSAEISCONN: return -EISCONN;
    case WSAENOTCONN: return -ENOTCONN;
    case WSAETIMEDOUT: return -ETIMEDOUT;
    case WSAECONNREFUSED: return -ECONNREFUSED;
    default: return -EIO;
  }
}

inline SOCKET AsSocket(HANDLE socket) { return reinterpret_cast<SOCKET>(socket); }

// Winsock's functions that are named like Linux ones, looked up in
// ws2_32.dll as binderd's own Winsock() and gesher-base's winsock.cc do
// (docs/decisions/0009-socket-fds.md): binderd links gesher-base, which
// defines bind, connect, getsockname, getpeername and getsockopt for its own
// fds, and the import library member that provides __imp_bind also defines
// bind, so importing them here would not link. A function that cannot be
// found fails its call with WSASYSCALLFAILURE.
struct Winsock {
  int (WSAAPI* bind)(SOCKET, const sockaddr*, int) = nullptr;
  int (WSAAPI* connect)(SOCKET, const sockaddr*, int) = nullptr;
  int (WSAAPI* getsockname)(SOCKET, sockaddr*, int*) = nullptr;
  int (WSAAPI* getpeername)(SOCKET, sockaddr*, int*) = nullptr;
  int (WSAAPI* getsockopt)(SOCKET, int, int, char*, int*) = nullptr;
};

namespace detail {

template <typename Function>
void Find(HMODULE module, const char* name, Function* function) {
  *function = module ? reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module, name))) : nullptr;
}

inline int Unavailable() {
  WSASetLastError(WSASYSCALLFAILURE);
  return SOCKET_ERROR;
}

}  // namespace detail

inline const Winsock& Ws() {
  static const Winsock api = [] {
    Winsock found;
    const HMODULE module = LoadLibraryW(L"ws2_32.dll");
    detail::Find(module, "bind", &found.bind);
    detail::Find(module, "connect", &found.connect);
    detail::Find(module, "getsockname", &found.getsockname);
    detail::Find(module, "getpeername", &found.getpeername);
    detail::Find(module, "getsockopt", &found.getsockopt);
    return found;
  }();
  return api;
}

inline int NativeBind(SOCKET socket, const sockaddr* address, int length) {
  return Ws().bind ? Ws().bind(socket, address, length) : detail::Unavailable();
}
inline int NativeConnect(SOCKET socket, const sockaddr* address, int length) {
  return Ws().connect ? Ws().connect(socket, address, length) : detail::Unavailable();
}
inline int NativeName(SOCKET socket, bool peer, sockaddr* address, int* length) {
  const auto query = peer ? Ws().getpeername : Ws().getsockname;
  return query ? query(socket, address, length) : detail::Unavailable();
}
inline int NativeOption(SOCKET socket, int level, int option, char* value, int* length) {
  return Ws().getsockopt ? Ws().getsockopt(socket, level, option, value, length) : detail::Unavailable();
}

namespace detail {

using QueryObject = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);

inline QueryObject NtQueryObjectFunction() {
  static const auto query = reinterpret_cast<QueryObject>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject")));
  return query;
}

// Whether the object's type name (class 2) or object name (class 1) is
// `expected`, or, with `below`, a name under it ("<expected>\\..."). Both
// begin with a UNICODE_STRING.
inline bool ObjectText(HANDLE handle, int information, const wchar_t* expected, bool below = false) {
  const auto query = NtQueryObjectFunction();
  struct Text {
    USHORT length, maximum;
    wchar_t* buffer;
  };
  alignas(8) unsigned char storage[512] = {};
  ULONG returned = 0;
  if (!query || query(handle, information, storage, sizeof(storage), &returned) < 0) return false;
  const auto& text = *reinterpret_cast<const Text*>(storage);
  const size_t bytes = std::wcslen(expected) * sizeof(wchar_t);
  const auto begin = reinterpret_cast<uintptr_t>(storage), at = reinterpret_cast<uintptr_t>(text.buffer);
  const size_t length = text.length;
  if (length % sizeof(wchar_t) != 0 || at < begin + sizeof(Text) || at + length > begin + sizeof(storage) ||
      length < bytes || std::memcmp(text.buffer, expected, bytes) != 0) return false;
  return length == bytes || (below && text.buffer[bytes / sizeof(wchar_t)] == L'\\');
}

}  // namespace detail

// Whether `handle` is a socket of the Windows socket driver (an AFD file
// handle), checked before Winsock touches a handle that came from an
// application: the object is a File whose kind is a pipe-like stream (as
// every socket reports), not a named or anonymous pipe, on \Device\Afd
// (or an endpoint under it).
// Any other handle (a pipe, a file, an event, a process) is refused.
inline bool AfdSocket(HANDLE handle) {
  if (!handle || handle == INVALID_HANDLE_VALUE) return false;
  // The type first: it never waits on the object.
  if (!detail::ObjectText(handle, 2 /* ObjectTypeInformation */, L"File")) return false;
  if (GetFileType(handle) != FILE_TYPE_PIPE) return false;
  if (GetNamedPipeInfo(handle, nullptr, nullptr, nullptr, nullptr)) return false;
  return detail::ObjectText(handle, 1 /* ObjectNameInformation */, L"\\Device\\Afd", true);
}

// Closes a handle that `AfdSocket` refused, without Winsock.
inline void CloseForeign(HANDLE handle) {
  if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
}

// A native AF_UNIX stream socket: the only kind Windows has, and the only
// kind a name is bound to or connected from here.
inline bool UnixStream(HANDLE socket) {
  WSAPROTOCOL_INFOW info{};
  int size = sizeof(info);
  return NativeOption(AsSocket(socket), SOL_SOCKET, SO_PROTOCOL_INFOW, reinterpret_cast<char*>(&info), &size) == 0 &&
         info.iAddressFamily == AF_UNIX && info.iSocketType == SOCK_STREAM;
}

// Whether the socket listens now (SO_ACCEPTCONN). Unknown is no. The
// application listens through its own handle, after the broker's bind: the
// broker's handle keeps the Winsock context it had when it bound (ADR 0088:
// a handle's provider context is not updated by another handle's bind,
// listen or connect), so the question goes to a new duplicate, whose context
// Winsock reads from the socket as it is now.
inline bool Listening(HANDLE socket) {
  HANDLE current = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), socket, GetCurrentProcess(), &current, 0, FALSE, DUPLICATE_SAME_ACCESS))
    return false;
  BOOL listening = FALSE;
  int size = sizeof(listening);
  const bool known =
      NativeOption(AsSocket(current), SOL_SOCKET, SO_ACCEPTCONN, reinterpret_cast<char*>(&listening), &size) == 0;
  if (closesocket(AsSocket(current)) != 0) CloseHandle(current);
  return known && listening != FALSE;
}

// Whether `copy` is the last handle of its kernel object. Unknown is no.
inline bool LastHandle(HANDLE copy) {
  struct BasicInformation {
    ULONG attributes;
    ACCESS_MASK granted_access;
    ULONG handle_count, pointer_count;
    ULONG reserved[10];
  } information{};
  const auto query = detail::NtQueryObjectFunction();
  ULONG length = 0;
  return query != nullptr &&
         query(copy, 0 /* ObjectBasicInformation */, &information, sizeof(information), &length) >= 0 &&
         information.handle_count == 1;
}

// Closes the broker's duplicate of a socket.
inline void CloseCopy(HANDLE socket) {
  if (socket && closesocket(AsSocket(socket)) != 0) CloseHandle(socket);
}

// This broker's transport prefix in `directory`, the environment's transport
// directory that the protected session prepared for it
// (abstract_transport_windows.h Prepare, passed as binderd's
// --abstract-transport): "<directory>\<pid, 8 hex digits>-". The directory
// must be one Problem accepts for this process's account, and every transport
// in it must fit sun_path; files a broker that is gone left behind are
// removed. Empty, with `*reason`, if it cannot serve: the table is then
// unavailable (EOPNOTSUPP), never moved anywhere else.
inline std::string TransportPrefix(const std::string& directory, const char** reason) {
  const char* ignored = nullptr;
  if (!reason) reason = &ignored;
  *reason = abstract_transport::PathProblem(directory);
  if (*reason) return {};
  HANDLE token = nullptr;
  std::vector<uint8_t> user(256);
  DWORD size = 0;
  BOOL have_user = FALSE;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    have_user = GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &size);
    if (!have_user && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
      user.resize(size);
      have_user = GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &size);
    }
    CloseHandle(token);
  }
  if (!have_user) {
    *reason = "the broker's account cannot be read";
    return {};
  }
  PSID self = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
  *reason = abstract_transport::Problem(std::wstring(directory.begin(), directory.end()), self);
  if (*reason) return {};
  char leaf[16];
  std::snprintf(leaf, sizeof(leaf), "%08lx-", static_cast<unsigned long>(GetCurrentProcessId()));
  const std::string prefix = directory + "\\" + leaf;
  WIN32_FIND_DATAA found;
  HANDLE search = FindFirstFileA((directory + "\\*-*").c_str(), &found);
  if (search != INVALID_HANDLE_VALUE) {
    do {
      if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      char* end = nullptr;
      const unsigned long pid = std::strtoul(found.cFileName, &end, 16);
      if (end != found.cFileName + 8 || *end != '-' || pid == GetCurrentProcessId()) continue;
      HANDLE owner = OpenProcess(SYNCHRONIZE, FALSE, pid);
      const bool alive = owner && WaitForSingleObject(owner, 0) == WAIT_TIMEOUT;
      if (owner) CloseHandle(owner);
      if (!alive) DeleteFileA((directory + "\\" + found.cFileName).c_str());
    } while (FindNextFileA(search, &found));
    FindClose(search);
  }
  return prefix;
}

// Whether the socket has a native name already: an abstract name's
// transport, a filesystem path, or, for an accepted socket, its listener's.
// Linux's bind refuses each with EINVAL (unix_bind: the socket has an address).
inline bool Named(HANDLE socket) {
  SOCKADDR_STORAGE storage{};
  int size = sizeof(storage);
  if (NativeName(AsSocket(socket), false, reinterpret_cast<sockaddr*>(&storage), &size) != 0) return false;
  const auto* bytes = reinterpret_cast<const char*>(&storage) + sizeof(ADDRESS_FAMILY);
  return size > static_cast<int>(sizeof(ADDRESS_FAMILY)) && bytes[0] != '\0';
}

// How many names a table takes (kNamesPerUid, kNamesPerEnvironment); a host
// test uses smaller ones.
struct Limits {
  size_t per_uid = kNamesPerUid;
  size_t per_environment = kNamesPerEnvironment;
};

// Which limit refused a bind (Table::Bind's `full`), for the broker's log.
enum class Full : uint8_t { kNone, kUid, kEnvironment };

// The names bound in one environment, with their native transports. Every
// call is serialized by the table's own lock; a native connect runs outside it.
// A bind or connect asks the kernel about the one name it needs (and a bind
// at its UID's limit about that UID's names); the collector (Reap, once a
// second in binderd) looks at every name.
class Table {
 public:
  explicit Table(std::string prefix, Limits limits = {}) : limits_(limits), prefix_(std::move(prefix)) {}
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;
  ~Table() {
    std::lock_guard<std::mutex> lock(mutex_);
    while (!entries_.empty()) RetireLocked(entries_.begin());
  }

  bool Available() const { return !prefix_.empty(); }

  // bind(2) of `socket`, the broker's own duplicate of the caller's socket,
  // to `name` (the bytes after sun_path's NUL). `owner` is the binding
  // process's context, frozen here, and `uid` its Android UID. The table
  // keeps `socket` on success and closes it otherwise. 0, or -ENOTSOCK (not a
  // socket of the Windows socket driver), -EOPNOTSUPP (no transport
  // directory, or not an AF_UNIX stream socket), -EINVAL (the socket has a
  // name already, abstract or a path), -ENOMEM (the UID or the environment
  // holds as many names as it may: `full` says which), -EADDRINUSE, or the
  // native bind's error.
  int Bind(HANDLE socket, const std::string& name, const policy::SecurityContext& owner, uint32_t uid,
           Full* full = nullptr) {
    if (full) *full = Full::kNone;
    if (!socket) return -EOPNOTSUPP;
    if (!AfdSocket(socket)) {
      CloseForeign(socket);
      return -ENOTSOCK;
    }
    struct Owned {
      HANDLE value;
      ~Owned() { CloseCopy(value); }
    } owned{socket};
    if (!Available() || !UnixStream(socket)) return -EOPNOTSUPP;
    if (Named(socket)) return -EINVAL;  // Linux: already bound
    if (name.size() > names::kMaxNameBytes) return -EINVAL;
    std::lock_guard<std::mutex> lock(mutex_);
    // A name whose last reference is gone already is free for this bind.
    if (const auto bound = names_.Bound(name)) {
      const auto entry = entries_.find(*bound);
      if (entry != entries_.end() && LastHandle(entry->second.socket)) RetireLocked(entry);
    }
    if (CountLocked(uid) >= limits_.per_uid) {
      ReapUidLocked(uid);
      if (CountLocked(uid) >= limits_.per_uid) {
        if (full) *full = Full::kUid;
        return -ENOMEM;
      }
    }
    // The collector frees the environment's closed names within a second.
    if (entries_.size() >= limits_.per_environment) {
      if (full) *full = Full::kEnvironment;
      return -ENOMEM;
    }
    const std::string path = NewPath();
    if (path.empty()) return -ENOMEM;
    const uint64_t id = next_++;
    if (const int reserved = names_.Bind(name, id, owner); reserved != 0) return reserved;
    SOCKADDR_STORAGE storage{};
    const int length = Address(path, &storage);
    if (NativeBind(AsSocket(socket), reinterpret_cast<const sockaddr*>(&storage), length) != 0) {
      const int error = WsaErrno(WSAGetLastError());
      names_.Release(id);
      return error;
    }
    entries_.emplace(id, Entry{socket, path, uid});
    by_path_.emplace(path, id);
    ++per_uid_[uid];
    owned.value = nullptr;
    return 0;
  }

  // connect(2) of `socket` (borrowed: the broker's duplicate of the
  // caller's socket) to `name`, for a caller in context `client`:
  // -ENOTSOCK (not a socket of the Windows socket driver), -ECONNREFUSED
  // (nobody bound the name, it does not listen, or its last reference is
  // gone), then -EACCES (Android's connect policy, against the context of the
  // process that bound it; the binding is untouched), else the native
  // connect's result.
  int Connect(HANDLE socket, const std::string& name, const policy::SecurityContext& client) {
    if (!socket) return -EOPNOTSUPP;
    if (!AfdSocket(socket)) return -ENOTSOCK;
    if (!Available() || !UnixStream(socket)) return -EOPNOTSUPP;
    std::string path;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto found = names::ResolveNative(names_, name, client,
          [this](uint64_t id) {
            const auto entry = entries_.find(id);
            return entry != entries_.end() && LastHandle(entry->second.socket);
          },
          [this](uint64_t id) {
            const auto entry = entries_.find(id);
            return entry != entries_.end() && Listening(entry->second.socket);
          });
      if (found.released) {
        const auto entry = entries_.find(found.endpoint);
        if (entry != entries_.end()) RetireLocked(entry);
      }
      if (found.status != 0) return found.status;
      const auto entry = entries_.find(found.endpoint);
      if (entry == entries_.end()) return -ECONNREFUSED;
      path = entry->second.path;
    }
    SOCKADDR_STORAGE storage{};
    const int length = Address(path, &storage);
    int error = NativeConnect(AsSocket(socket), reinterpret_cast<const sockaddr*>(&storage), length) == 0
                    ? 0 : WSAGetLastError();
    if (error == WSAEWOULDBLOCK || error == WSAEINPROGRESS) {
      // A non-blocking socket: Linux's AF_UNIX connect completes at once.
      WSAPOLLFD poll{AsSocket(socket), POLLWRNORM, 0};
      const int ready = WSAPoll(&poll, 1, static_cast<INT>(kConnectWaitMs));
      int result = 0, size = sizeof(result);
      if (ready <= 0) {
        error = WSAEWOULDBLOCK;
      } else if (NativeOption(AsSocket(socket), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&result), &size) != 0) {
        error = WSAGetLastError();
      } else {
        error = result;
      }
    }
    // The name was resolved: a transport that went away since refuses.
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == WSAENETUNREACH) {
      error = WSAECONNREFUSED;
    }
    return WsaErrno(error);
  }

  // The abstract name behind `socket`'s native name (its own, or its peer's
  // with `peer`): 0 with `name`, or -ENOENT when the socket has no native
  // name or that name is no bound name's transport. For a process that got
  // the socket through fork, exec or SCM_RIGHTS, or accepted it from such a
  // listener, which knows only the native name; the broker reads it from the
  // socket itself.
  int Name(HANDLE socket, bool peer, std::string* name) {
    if (!socket) return -EOPNOTSUPP;
    if (!AfdSocket(socket)) return -ENOTSOCK;
    if (!Available()) return -EOPNOTSUPP;
    if (!UnixStream(socket)) return -ENOENT;
    SOCKADDR_STORAGE storage{};
    int size = sizeof(storage);
    auto* address = reinterpret_cast<sockaddr*>(&storage);
    if (NativeName(AsSocket(socket), peer, address, &size) != 0) {
      const int error = WSAGetLastError();
      // Winsock's getsockname of a socket that was never bound is WSAEINVAL;
      // Linux's has no name, and so no abstract one. getpeername's
      // WSAENOTCONN stays ENOTCONN, as on Linux.
      return !peer && error == WSAEINVAL ? -ENOENT : WsaErrno(error);
    }
    const auto* bytes = reinterpret_cast<const char*>(&storage) + sizeof(ADDRESS_FAMILY);
    const size_t available = size > static_cast<int>(sizeof(ADDRESS_FAMILY))
                                 ? static_cast<size_t>(size) - sizeof(ADDRESS_FAMILY) : 0;
    const std::string path(bytes, strnlen(bytes, available < kPathBytes ? available : kPathBytes));
    if (path.empty()) return -ENOENT;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = by_path_.find(path);
    if (entry == by_path_.end()) return -ENOENT;
    const auto found = names_.NameOf(entry->second);
    if (!found) return -ENOENT;
    *name = *found;
    return 0;
  }

  // Frees every name whose bound socket no process but the broker holds any
  // more (unix(7): "Abstract sockets automatically disappear when all open
  // references to the socket are closed"). One kernel query per name: the
  // collector's, not a bind's.
  void Reap() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
      const auto current = it++;
      if (LastHandle(current->second.socket)) RetireLocked(current);
    }
  }

  size_t Size() {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
  }

  // Names `uid` holds.
  size_t Count(uint32_t uid) {
    std::lock_guard<std::mutex> lock(mutex_);
    return CountLocked(uid);
  }

 private:
  struct Entry {
    HANDLE socket;     // the broker's duplicate of the bound socket
    std::string path;  // its transport file
    uint32_t uid;      // the binding process's Android UID
  };

  static int Address(const std::string& path, SOCKADDR_STORAGE* storage) {
    auto* family = reinterpret_cast<ADDRESS_FAMILY*>(storage);
    *family = AF_UNIX;
    std::memcpy(reinterpret_cast<char*>(storage) + sizeof(ADDRESS_FAMILY), path.c_str(), path.size() + 1);
    return static_cast<int>(sizeof(ADDRESS_FAMILY) + path.size() + 1);
  }

  std::string NewPath() const {
    unsigned char random[kLeafDigits / 2];
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
      return {};
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string path = prefix_;
    for (unsigned char byte : random) {
      path += digits[byte >> 4];
      path += digits[byte & 15];
    }
    return path;
  }

  size_t CountLocked(uint32_t uid) const {
    const auto found = per_uid_.find(uid);
    return found == per_uid_.end() ? 0 : found->second;
  }

  // The duplicate is the bound socket's last handle: closing it closes the
  // socket, and its file goes.
  void RetireLocked(std::map<uint64_t, Entry>::iterator entry) {
    CloseCopy(entry->second.socket);
    DeleteFileA(entry->second.path.c_str());
    names_.Release(entry->first);
    by_path_.erase(entry->second.path);
    const auto count = per_uid_.find(entry->second.uid);
    if (count != per_uid_.end() && --count->second == 0) per_uid_.erase(count);
    entries_.erase(entry);
  }

  // At most limits_.per_uid kernel queries.
  void ReapUidLocked(uint32_t uid) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      const auto current = it++;
      if (current->second.uid == uid && LastHandle(current->second.socket)) RetireLocked(current);
    }
  }

  std::mutex mutex_;
  names::Registry<uint64_t> names_;
  std::map<uint64_t, Entry> entries_;
  std::map<std::string, uint64_t> by_path_;
  std::map<uint32_t, size_t> per_uid_;
  uint64_t next_ = 1;
  const Limits limits_;
  const std::string prefix_;
};

}  // namespace gesher::abstract_native
