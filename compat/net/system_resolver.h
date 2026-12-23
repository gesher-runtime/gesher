// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
//
// Windows' resolver with a deadline, for judging a configured proxy's name
// (desktop_proxy_settings.h, Reach::resolve): GetAddrInfoExW (AF_UNSPEC, every
// name space, as getaddrinfo and Chromium's system resolver look a name up)
// run asynchronously, waited for at most the time given, and cancelled after.
// Winsock is loaded at run time (as webview_host.cc loads iphlpapi), so the
// libraries that include this need no new import.
//
// Include before <windows.h> (or anything that includes it): winsock2.h must
// come first.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "desktop_proxy_settings.h"

namespace gesher::net::desktop_proxy {

namespace detail {
struct Winsock {
  using Startup = int(WSAAPI*)(WORD, LPWSADATA);
  using Cleanup = int(WSAAPI*)();
  using Lookup = INT(WSAAPI*)(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW*, timeval*,
                              LPOVERLAPPED, LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE);
  using Result = INT(WSAAPI*)(LPOVERLAPPED);
  using Cancel = INT(WSAAPI*)(LPHANDLE);
  using Free = void(WSAAPI*)(PADDRINFOEXW);
  Startup startup = nullptr;
  Cleanup cleanup = nullptr;
  Lookup lookup = nullptr;
  Result result = nullptr;
  Cancel cancel = nullptr;
  Free free = nullptr;
  bool usable() const { return startup && cleanup && lookup && result && cancel && free; }
};

inline const Winsock& LoadWinsock() {
  static const Winsock winsock = [] {
    Winsock api;
    const HMODULE module = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return api;
    const auto procedure = [module](const char* name) { return reinterpret_cast<void*>(GetProcAddress(module, name)); };
    api.startup = reinterpret_cast<Winsock::Startup>(procedure("WSAStartup"));
    api.cleanup = reinterpret_cast<Winsock::Cleanup>(procedure("WSACleanup"));
    api.lookup = reinterpret_cast<Winsock::Lookup>(procedure("GetAddrInfoExW"));
    api.result = reinterpret_cast<Winsock::Result>(procedure("GetAddrInfoExOverlappedResult"));
    api.cancel = reinterpret_cast<Winsock::Cancel>(procedure("GetAddrInfoExCancel"));
    api.free = reinterpret_cast<Winsock::Free>(procedure("FreeAddrInfoExW"));
    return api;
  }();
  return winsock;
}

// One lookup's state. GetAddrInfoExW writes into it until it completes, so it
// is freed only after completion; a lookup that does not complete even after
// its cancellation keeps it (and Winsock's reference) for good.
struct PendingLookup {
  OVERLAPPED overlapped{};
  ADDRINFOEXW hints{};
  ADDRINFOEXW* result = nullptr;
  HANDLE cancel = nullptr;
  std::wstring name;
};
}  // namespace detail

// The addresses of name (both families, deduplicated, in the resolver's
// order), waiting at most timeout_ms. false: Winsock or the asynchronous
// lookup is unavailable, the lookup failed or timed out, or it gave no
// address (or more than 256).
inline bool ResolveWithin(std::wstring_view name, uint32_t timeout_ms, std::vector<Address>* out) {
  out->clear();
  const auto& api = detail::LoadWinsock();
  if (!timeout_ms || name.empty() || name.size() > 255 || name.find(L'\0') != std::wstring_view::npos ||
      !api.usable())
    return false;
  WSADATA data;
  if (api.startup(MAKEWORD(2, 2), &data) != 0) return false;
  auto* lookup = new (std::nothrow) detail::PendingLookup;
  HANDLE event = lookup ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr;
  if (!event) {
    delete lookup;
    api.cleanup();
    return false;
  }
  lookup->name.assign(name);
  lookup->overlapped.hEvent = event;
  lookup->hints.ai_family = AF_UNSPEC;
  lookup->hints.ai_socktype = SOCK_STREAM;
  lookup->hints.ai_protocol = IPPROTO_TCP;
  INT status = api.lookup(lookup->name.c_str(), nullptr, NS_ALL, nullptr, &lookup->hints, &lookup->result,
                          nullptr, &lookup->overlapped, nullptr, &lookup->cancel);
  if (status == WSA_IO_PENDING) {
    if (WaitForSingleObject(event, timeout_ms) == WAIT_OBJECT_0) {
      status = api.result(&lookup->overlapped);
    } else {
      // Too slow: cancel, and wait briefly for the cancellation to complete
      // before the state may be freed.
      api.cancel(&lookup->cancel);
      if (WaitForSingleObject(event, 100) != WAIT_OBJECT_0) return false;  // keeps lookup, event, Winsock
      status = WSAETIMEDOUT;
    }
  }
  bool resolved = false;
  if (status == NO_ERROR) {
    size_t count = 0;
    for (const ADDRINFOEXW* entry = lookup->result; entry; entry = entry->ai_next) {
      Address address;
      if (entry->ai_family == AF_INET && entry->ai_addr && entry->ai_addrlen >= sizeof(sockaddr_in)) {
        address.family = 4;
        memcpy(address.bytes.data(), &reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr, 4);
      } else if (entry->ai_family == AF_INET6 && entry->ai_addr && entry->ai_addrlen >= sizeof(sockaddr_in6)) {
        address.family = 6;
        memcpy(address.bytes.data(), &reinterpret_cast<const sockaddr_in6*>(entry->ai_addr)->sin6_addr, 16);
      } else {
        continue;
      }
      if (++count > 256) {
        out->clear();
        break;
      }
      bool known = false;
      for (const auto& seen : *out) known = known || (seen.family == address.family && seen.bytes == address.bytes);
      if (!known) out->push_back(address);
    }
    resolved = count <= 256 && !out->empty();
  }
  if (lookup->result) api.free(lookup->result);
  CloseHandle(event);
  delete lookup;
  api.cleanup();
  if (!resolved) out->clear();
  return resolved;
}

// The WebView host's Reach::resolve: ResolveWithin, all names of one
// judgment sharing one budget of budget_ms (WithinBudget).
inline std::function<bool(std::wstring_view, std::vector<Address>*)> SystemResolver(uint32_t budget_ms) {
  return WithinBudget(
      budget_ms, [] { return static_cast<uint64_t>(GetTickCount64()); },
      [](std::wstring_view name, uint32_t timeout_ms, std::vector<Address>* out) {
        return ResolveWithin(name, timeout_ms, out);
      });
}

}  // namespace gesher::net::desktop_proxy
