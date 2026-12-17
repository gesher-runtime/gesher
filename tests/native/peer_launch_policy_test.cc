// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The broker's authenticated identity record keeps the launch policy the
// private launcher enrolled an application with (#733): the seapp_contexts
// inputs the abstract-socket connect decision needs. Runs against the real
// production Registry with this process's actual Windows identity; it does
// not exercise the launcher wire or AppContainer enrollment.

#include <windows.h>

#include <cstdio>
#include <optional>

#include "../../compat/binder/peer_registry.h"

namespace {

namespace peers = gesher::binder_peer;
namespace policy = gesher::android_connect;

int g_failures = 0;

void Check(bool condition, const char* what) {
  std::printf("%s  %s\n", condition ? "PASS" : "FAIL", what);
  if (!condition) ++g_failures;
}

peers::OwnedHandle OpenSelf(DWORD pid) {
  return peers::OwnedHandle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE |
                                        PROCESS_DUP_HANDLE, FALSE, pid));
}

constexpr std::array<uint8_t, 16> kInstallation{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

bool SamePolicy(const std::optional<policy::LaunchPolicy>& actual, policy::LaunchPolicy expected) {
  return actual && actual->Pack() == expected.Pack();
}

}  // namespace

int main() {
  gesher::process_identity::Process self;
  if (!gesher::process_identity::ReadLiveProcess(GetCurrentProcess(), &self)) {
    std::printf("FAIL  read this process's identity (%lu)\n", GetLastError());
    return 1;
  }
  const policy::LaunchPolicy legacy{policy::AppClass::kOrdinary, 26};

  {
    peers::Registry registry(self.principal);
    Check(registry.Enroll(OpenSelf(self.pid), self.pid, self.birth, peers::Role::kUnisolatedApplication,
                          10050, kInstallation, nullptr, "example.legacy", legacy),
          "an application enrolls with its launch policy");
    const auto peer = registry.FindGeneration(self.pid, self.birth, peers::Role::kApplication);
    Check(peer && SamePolicy(peer->launch_policy, legacy), "the enrolled peer keeps that launch policy");
  }
  {
    peers::Registry registry(self.principal);
    Check(registry.Enroll(OpenSelf(self.pid), self.pid, self.birth, peers::Role::kUnisolatedApplication,
                          10051, kInstallation, nullptr, "example.unclassified"),
          "an application enrolls without a launch policy");
    const auto peer = registry.FindGeneration(self.pid, self.birth, peers::Role::kApplication);
    Check(peer && !peer->launch_policy, "a peer enrolled without one has none");
  }
  {
    peers::Registry registry(self.principal);
    Check(!registry.Enroll(OpenSelf(self.pid), self.pid, self.birth, peers::Role::kSystemServer, 1000, {},
                           nullptr, {}, legacy),
          "a system role cannot be enrolled with an application launch policy");
    Check(registry.Enroll(OpenSelf(self.pid), self.pid, self.birth, peers::Role::kSystemServer, 1000, {},
                          nullptr),
          "the same system role enrolls without one");
    const auto peer = registry.FindGeneration(self.pid, self.birth, peers::Role::kSystemServer);
    Check(peer && !peer->launch_policy, "the system server carries no launch policy");
  }
  std::printf("peer launch policy: %d failures\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
