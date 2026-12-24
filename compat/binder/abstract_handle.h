// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The application's side of the protected runtime's abstract AF_UNIX
// namespace (#733, abstract_native.h): a handle of its own socket that its
// Winsock agrees with after the broker bound or connected that socket.
//
// Winsock keeps a provider context for each socket handle a process knows,
// read from the socket once, when the process first uses the handle, and
// written back by that process's own bind, listen and connect. The broker
// binds or connects through its own duplicate of the application's socket,
// so the application's handle keeps the context it had: the socket is bound,
// but listen, accept and getsockname on that handle fail with WSAEINVAL; it
// is connected, but getpeername and shutdown fail with WSAENOTCONN (bytes
// still flow). SO_UPDATE_CONNECT_CONTEXT does not refresh it. A handle that
// WSADuplicateSocket makes for the same process is new to Winsock there,
// which reads its context from the socket as it is now: it listens, accepts
// and names the socket (the Windows CI's probes in
// tests/native/abstract_native_windows_test.cc).
//
// gesher-base (winsock.cc ws::Refresh) and the Windows host test use this
// one function. Win32 only, header-only; Winsock's functions named like Linux
// ones are looked up in ws2_32.dll, since gesher-base defines its own.

#include <winsock2.h>
#include <windows.h>

#include <initializer_list>

namespace gesher::abstract_native {

// Winsock's functions that are named like Linux ones, looked up in
// ws2_32.dll as binderd's own Winsock() and gesher-base's winsock.cc do
// (docs/decisions/0009-socket-fds.md): binderd links gesher-base, which
// defines bind, connect, getsockname, getpeername, getsockopt and setsockopt
// for its own fds, and the import library member that provides __imp_bind
// also defines bind, so importing them here would not link. A function that
// cannot be found fails its call with WSASYSCALLFAILURE.
struct Winsock {
  int (WSAAPI* bind)(SOCKET, const sockaddr*, int) = nullptr;
  int (WSAAPI* connect)(SOCKET, const sockaddr*, int) = nullptr;
  int (WSAAPI* getsockname)(SOCKET, sockaddr*, int*) = nullptr;
  int (WSAAPI* getpeername)(SOCKET, sockaddr*, int*) = nullptr;
  int (WSAAPI* getsockopt)(SOCKET, int, int, char*, int*) = nullptr;
  int (WSAAPI* setsockopt)(SOCKET, int, int, const char*, int) = nullptr;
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
    detail::Find(module, "setsockopt", &found.setsockopt);
    return found;
  }();
  return api;
}

inline int NativeOption(SOCKET socket, int level, int option, char* value, int* length) {
  return Ws().getsockopt ? Ws().getsockopt(socket, level, option, value, length) : detail::Unavailable();
}
inline int NativeSetOption(SOCKET socket, int level, int option, const char* value, int length) {
  return Ws().setsockopt ? Ws().setsockopt(socket, level, option, value, length) : detail::Unavailable();
}

// A new handle of `socket` for this process, whose Winsock context is the
// socket's as it is now: WSADuplicateSocketW for this process, then
// WSASocketW(FROM_PROTOCOL_INFO) with `flags` (gesher-base's own socket
// flags: WSA_FLAG_OVERLAPPED, not inheritable). Winsock keeps the send and
// receive timeouts in the context of the handle that set them, so they are
// copied from `socket`; the blocking mode is set to `nonblocking`. `socket`
// is left as it is, open: the caller decides when it closes. INVALID_SOCKET,
// with WSAGetLastError, if Winsock cannot make the handle.
inline SOCKET CurrentHandle(SOCKET socket, DWORD flags, bool nonblocking) {
  WSAPROTOCOL_INFOW info{};
  if (WSADuplicateSocketW(socket, GetCurrentProcessId(), &info) != 0) return INVALID_SOCKET;
  const SOCKET current = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, flags);
  if (current == INVALID_SOCKET) return INVALID_SOCKET;
  for (const int option : {SO_RCVTIMEO, SO_SNDTIMEO}) {
    DWORD timeout = 0;
    int size = sizeof(timeout);
    if (NativeOption(socket, SOL_SOCKET, option, reinterpret_cast<char*>(&timeout), &size) == 0 &&
        size == static_cast<int>(sizeof(timeout))) {
      NativeSetOption(current, SOL_SOCKET, option, reinterpret_cast<const char*>(&timeout), static_cast<int>(sizeof(timeout)));
    }
  }
  u_long mode = nonblocking ? 1 : 0;
  if (ioctlsocket(current, FIONBIO, &mode) != 0) {
    const int error = WSAGetLastError();
    closesocket(current);
    WSASetLastError(error);
    return INVALID_SOCKET;
  }
  return current;
}

}  // namespace gesher::abstract_native
