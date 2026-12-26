// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once

namespace gesher::network_policy {
struct Grants { bool internet = false, private_network = false, host_loopback = false; };

// The process's own kernel token, as gesher_inet_allowed (<gesher/inet.h>) reads it.
struct InetToken {
  bool inspected = false;              // the token could be read
  bool app_container = false;          // TokenIsAppContainer
  bool android_internet = false;       // the logical gesherInternet capability
  bool system_server = false;          // the protected authority's own SystemServer
  bool native_internet_client = false; // Windows' internetClient capability
};

// Whether a token may create inet sockets and look names up. An unread token never
// may; a process outside an AppContainer may. An application container needs the
// logical Android INTERNET grant: a native capability alone never stands for it.
// The protected SystemServer is the one container the authority starts with
// internetClient and no logical grant: it uses Windows' resolver and sockets directly
// (binder_endpoint::UsesProtectedNetwork excludes it), so its native internetClient
// is what lets it reach the network (App Links, asset links, downloads; #964).
inline bool InetAllowed(const InetToken& token) {
  if (!token.inspected) return false;
  if (!token.app_container) return true;
  return token.android_internet || (token.system_server && token.native_internet_client);
}
}
