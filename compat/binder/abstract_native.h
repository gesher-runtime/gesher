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
// process) and:
//
//   bind     takes the name in the table (abstract_names.h: EADDRINUSE for
//            every caller) and binds the socket natively to a transport file
//            of its own, in a directory only the broker's account and SYSTEM
//            can open (PrivateDirectoryPrefix). No application can open or
//            connect to that file, and no path ever comes from the guest.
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
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "abstract_names.h"

namespace gesher::abstract_native {

namespace names = gesher::abstract_names;
namespace policy = gesher::android_connect;

// sun_path, NUL included.
inline constexpr size_t kPathBytes = 108;
// Random hexadecimal digits of a transport file's leaf.
inline constexpr size_t kLeafDigits = 16;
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

// A native AF_UNIX stream socket: the only kind Windows has, and the only
// kind a name is bound to or connected from here.
inline bool UnixStream(HANDLE socket) {
  WSAPROTOCOL_INFOW info{};
  int size = sizeof(info);
  return getsockopt(AsSocket(socket), SOL_SOCKET, SO_PROTOCOL_INFOW, reinterpret_cast<char*>(&info), &size) == 0 &&
         info.iAddressFamily == AF_UNIX && info.iSocketType == SOCK_STREAM;
}

// Whether the socket listens now (SO_ACCEPTCONN). Unknown is no.
inline bool Listening(HANDLE socket) {
  BOOL listening = FALSE;
  int size = sizeof(listening);
  return getsockopt(AsSocket(socket), SOL_SOCKET, SO_ACCEPTCONN, reinterpret_cast<char*>(&listening), &size) == 0 &&
         listening != FALSE;
}

// Whether `copy` is the last handle of its kernel object. Unknown is no.
inline bool LastHandle(HANDLE copy) {
  struct BasicInformation {
    ULONG attributes;
    ACCESS_MASK granted_access;
    ULONG handle_count, pointer_count;
    ULONG reserved[10];
  } information{};
  using Query = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
  static const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject")));
  ULONG length = 0;
  return query != nullptr &&
         query(copy, 0 /* ObjectBasicInformation */, &information, sizeof(information), &length) >= 0 &&
         information.handle_count == 1;
}

inline bool SameObject(HANDLE left, HANDLE right) {
  using Compare = BOOL(WINAPI*)(HANDLE, HANDLE);
  static const auto compare = reinterpret_cast<Compare>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles")));
  return left && right && compare && compare(left, right);
}

// Closes the broker's duplicate of a socket.
inline void CloseCopy(HANDLE socket) {
  if (socket && closesocket(AsSocket(socket)) != 0) CloseHandle(socket);
}

// The transport directory `parent`\gesher-abstract and this broker's leaf
// prefix in it ("<pid, 8 hex digits>-"). The directory is the account's own,
// open to it and SYSTEM only, with no inherited access, so no AppContainer
// and no other account reaches its files; a directory someone else owns, or
// a reparse point, is refused. Files a broker that is gone left behind are
// removed. Empty if there is no such place or a transport name would not
// fit sun_path.
inline std::string PrivateDirectoryPrefix(std::string parent) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
  std::vector<uint8_t> user(256);
  DWORD size = 0;
  BOOL have_user = GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &size);
  if (!have_user && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
    user.resize(size);
    have_user = GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &size);
  }
  CloseHandle(token);
  if (!have_user) return {};
  PSID self = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
  alignas(8) BYTE system[SECURITY_MAX_SID_SIZE];
  DWORD system_size = sizeof(system);
  if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system, &system_size)) return {};
  const DWORD acl_size = static_cast<DWORD>(sizeof(ACL) + 2 * sizeof(ACCESS_ALLOWED_ACE)) +
                         GetLengthSid(self) + GetLengthSid(system);
  std::vector<uint8_t> acl_bytes(acl_size);
  auto* acl = reinterpret_cast<PACL>(acl_bytes.data());
  constexpr DWORD inherit = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
  SECURITY_DESCRIPTOR descriptor;
  if (!InitializeAcl(acl, acl_size, ACL_REVISION) ||
      !AddAccessAllowedAceEx(acl, ACL_REVISION, inherit, FILE_ALL_ACCESS, self) ||
      !AddAccessAllowedAceEx(acl, ACL_REVISION, inherit, FILE_ALL_ACCESS, system) ||
      !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
      !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
      !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) return {};
  while (!parent.empty() && (parent.back() == '\\' || parent.back() == '/')) parent.pop_back();
  if (parent.empty()) return {};
  const std::string directory = parent + "\\gesher-abstract";
  for (unsigned char c : directory) {
    if (c < 0x20 || c >= 0x7f) return {};
  }
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), &descriptor, FALSE};
  if (!CreateDirectoryA(directory.c_str(), &attributes)) {
    if (GetLastError() != ERROR_ALREADY_EXISTS) return {};
    const DWORD existing = GetFileAttributesA(directory.c_str());
    if (existing == INVALID_FILE_ATTRIBUTES || !(existing & FILE_ATTRIBUTE_DIRECTORY) ||
        (existing & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    DWORD needed = 0;
    GetFileSecurityA(directory.c_str(), OWNER_SECURITY_INFORMATION, nullptr, 0, &needed);
    if (needed == 0) return {};
    std::vector<uint8_t> owner_bytes(needed);
    PSID owner = nullptr;
    BOOL defaulted = FALSE;
    if (!GetFileSecurityA(directory.c_str(), OWNER_SECURITY_INFORMATION, owner_bytes.data(), needed, &needed) ||
        !GetSecurityDescriptorOwner(owner_bytes.data(), &owner, &defaulted) || !owner || !EqualSid(owner, self) ||
        !SetFileSecurityA(directory.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                          &descriptor)) return {};
  }
  char leaf[16];
  std::snprintf(leaf, sizeof(leaf), "%08lx-", static_cast<unsigned long>(GetCurrentProcessId()));
  const std::string prefix = directory + "\\" + leaf;
  if (prefix.size() + kLeafDigits >= kPathBytes) return {};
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

// The names bound in one environment, with their native transports. Every
// call is serialized by the table's own lock; a native connect runs outside it.
class Table {
 public:
  explicit Table(std::string prefix) : prefix_(std::move(prefix)) {}
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;
  ~Table() {
    std::lock_guard<std::mutex> lock(mutex_);
    while (!entries_.empty()) RetireLocked(entries_.begin());
  }

  bool Available() const { return !prefix_.empty(); }

  // bind(2) of `socket`, the broker's own duplicate of the caller's socket,
  // to `name` (the bytes after sun_path's NUL). `owner` is the binding
  // process's context, frozen here. The table keeps `socket` on success and
  // closes it otherwise. 0, or -EADDRINUSE, -EINVAL (the socket is bound
  // already), -EOPNOTSUPP (no transport directory, or not an AF_UNIX stream
  // socket), or the native bind's error.
  int Bind(HANDLE socket, const std::string& name, const policy::SecurityContext& owner) {
    struct Owned {
      HANDLE value;
      ~Owned() { CloseCopy(value); }
    } owned{socket};
    if (!Available() || !socket) return -EOPNOTSUPP;
    if (!UnixStream(socket)) return -EOPNOTSUPP;
    std::lock_guard<std::mutex> lock(mutex_);
    // A name whose last reference is gone already is free for this bind.
    ReapLocked();
    for (const auto& entry : entries_) {
      if (SameObject(entry.second.socket, socket)) return -EINVAL;  // Linux: already bound
    }
    const std::string path = NewPath();
    if (path.empty()) return -ENOMEM;
    const uint64_t id = next_++;
    if (const int reserved = names_.Bind(name, id, owner); reserved != 0) return reserved;
    SOCKADDR_STORAGE storage{};
    const int length = Address(path, &storage);
    if (bind(AsSocket(socket), reinterpret_cast<const sockaddr*>(&storage), length) != 0) {
      const int error = WsaErrno(WSAGetLastError());
      names_.Release(id);
      return error;
    }
    entries_.emplace(id, Entry{socket, path});
    owned.value = nullptr;
    return 0;
  }

  // connect(2) of `socket` (borrowed: the broker's duplicate of the
  // caller's socket) to `name`, for a caller in context `client`:
  // -ECONNREFUSED (nobody bound the name, it does not listen, or its last
  // reference is gone), then -EACCES (Android's connect policy, against the
  // context of the process that bound it; the binding is untouched), else
  // the native connect's result.
  int Connect(HANDLE socket, const std::string& name, const policy::SecurityContext& client) {
    if (!Available() || !socket) return -EOPNOTSUPP;
    if (!UnixStream(socket)) return -EOPNOTSUPP;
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
    int error = connect(AsSocket(socket), reinterpret_cast<const sockaddr*>(&storage), length) == 0
                    ? 0 : WSAGetLastError();
    if (error == WSAEWOULDBLOCK || error == WSAEINPROGRESS) {
      // A non-blocking socket: Linux's AF_UNIX connect completes at once.
      WSAPOLLFD poll{AsSocket(socket), POLLWRNORM, 0};
      const int ready = WSAPoll(&poll, 1, static_cast<INT>(kConnectWaitMs));
      int result = 0, size = sizeof(result);
      if (ready <= 0) {
        error = WSAEWOULDBLOCK;
      } else if (getsockopt(AsSocket(socket), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&result), &size) != 0) {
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
  // with `peer`): 0 with `name`, or -ENOENT when that native name is no
  // bound name's transport. For a process that got the socket through fork,
  // exec or SCM_RIGHTS, or accepted it from such a listener, which knows only
  // the native name; the broker reads it from the socket itself.
  int Name(HANDLE socket, bool peer, std::string* name) {
    if (!Available() || !socket) return -EOPNOTSUPP;
    if (!UnixStream(socket)) return -ENOENT;
    SOCKADDR_STORAGE storage{};
    int size = sizeof(storage);
    auto* address = reinterpret_cast<sockaddr*>(&storage);
    if ((peer ? getpeername : getsockname)(AsSocket(socket), address, &size) != 0) {
      return WsaErrno(WSAGetLastError());
    }
    const auto* bytes = reinterpret_cast<const char*>(&storage) + sizeof(ADDRESS_FAMILY);
    const size_t available = size > static_cast<int>(sizeof(ADDRESS_FAMILY))
                                 ? static_cast<size_t>(size) - sizeof(ADDRESS_FAMILY) : 0;
    const std::string path(bytes, strnlen(bytes, available < kPathBytes ? available : kPathBytes));
    if (path.empty()) return -ENOENT;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : entries_) {
      if (entry.second.path != path) continue;
      const auto found = names_.NameOf(entry.first);
      if (!found) return -ENOENT;
      *name = *found;
      return 0;
    }
    return -ENOENT;
  }

  // Frees every name whose bound socket no process but the broker holds any
  // more (unix(7): "Abstract sockets automatically disappear when all open
  // references to the socket are closed").
  void Reap() {
    std::lock_guard<std::mutex> lock(mutex_);
    ReapLocked();
  }

  size_t Size() {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
  }

 private:
  struct Entry {
    HANDLE socket;     // the broker's duplicate of the bound socket
    std::string path;  // its transport file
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

  // The duplicate is the bound socket's last handle: closing it closes the
  // socket, and its file goes.
  void RetireLocked(std::map<uint64_t, Entry>::iterator entry) {
    CloseCopy(entry->second.socket);
    DeleteFileA(entry->second.path.c_str());
    names_.Release(entry->first);
    entries_.erase(entry);
  }

  void ReapLocked() {
    for (auto it = entries_.begin(); it != entries_.end();) {
      const auto current = it++;
      if (LastHandle(current->second.socket)) RetireLocked(current);
    }
  }

  std::mutex mutex_;
  names::Registry<uint64_t> names_;
  std::map<uint64_t, Entry> entries_;
  uint64_t next_ = 1;
  const std::string prefix_;
};

}  // namespace gesher::abstract_native
