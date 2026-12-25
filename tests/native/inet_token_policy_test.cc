// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Which process tokens may create inet sockets and look names up
// (gesher_inet_allowed, <gesher/inet.h>; compat/binder/network_grants.h).
// The protected SystemServer runs in an AppContainer with Windows'
// internetClient and privateNetworkClientServer and without the logical
// gesherInternet grant (compat/usb_storage/protected_runtime_session.cc); its
// App Links verifier failed every domain with "missing INTERNET permission"
// until it was admitted here (#964). An application container still needs
// the logical grant: its native capability alone never stands for it.
//
// Portable: no Windows headers. Built on Linux by tools/test_inet_token_policy.py
// and on Windows by ci.yml windows-host-contracts (cl /std:c++17 /W4 /WX).

#include "../../compat/binder/network_grants.h"

#include <cstdio>
#include <string>

namespace {

using gesher::network_policy::InetAllowed;
using gesher::network_policy::InetToken;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const std::string& what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL  %s\n", what.c_str());
  } else {
    std::printf("ok    %s\n", what.c_str());
  }
}

InetToken Token(bool inspected, bool container, bool android, bool server, bool native) {
  InetToken token;
  token.inspected = inspected;
  token.app_container = container;
  token.android_internet = android;
  token.system_server = server;
  token.native_internet_client = native;
  return token;
}

}  // namespace

int main() {
  // A token that cannot be read never admits the network, whatever else is claimed.
  for (int bits = 0; bits < 16; ++bits) {
    const bool container = (bits & 1) != 0, android = (bits & 2) != 0;
    const bool server = (bits & 4) != 0, native = (bits & 8) != 0;
    Check(!InetAllowed(Token(false, container, android, server, native)),
          "unread token refused (row " + std::to_string(bits) + ")");
  }
  // Outside an AppContainer (developer device, portable mode): the Windows user's own
  // network; GESHER_INET still applies before this check.
  Check(InetAllowed(Token(true, false, false, false, false)), "uncontained process admitted");
  Check(InetAllowed(Token(true, false, false, true, false)), "uncontained SystemServer admitted");
  // Application containers: only the logical Android INTERNET grant.
  Check(InetAllowed(Token(true, true, true, false, true)), "app with gesherInternet admitted");
  Check(InetAllowed(Token(true, true, true, false, false)), "gesherInternet alone admits an app");
  Check(!InetAllowed(Token(true, true, false, false, false)), "app without INTERNET refused");
  Check(!InetAllowed(Token(true, true, false, false, true)),
        "native internetClient alone does not admit an app");
  // The protected SystemServer: Windows' internetClient, no logical grant (#964).
  Check(InetAllowed(Token(true, true, false, true, true)),
        "protected SystemServer with internetClient admitted");
  Check(!InetAllowed(Token(true, true, false, true, false)),
        "protected SystemServer without internetClient refused");
  std::printf("inet token policy: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
