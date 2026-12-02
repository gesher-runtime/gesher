// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "network_policy.h"
#include "brokered_network.h"

#include <vector>
#include "../framework/app_container.h"
#include "../posix/include/gesher/windows_process_identity.h"

namespace gesher::network_broker {
network_policy::Grants ReadGrants(HANDLE process) {
  network_policy::Grants grants;
  std::vector<BYTE> bytes;
  if (!process_identity::ReadCapabilities(process, &bytes)) return grants;
  const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(bytes.data());
  if (groups->GroupCount > 256 ||
      bytes.size() < offsetof(TOKEN_GROUPS, Groups) + groups->GroupCount * sizeof(SID_AND_ATTRIBUTES)) return grants;
  // Logical Android grants deliberately do not grant native Windows Internet
  // access: internetClient would also expose LANs classified Public by Windows.
  // Every application endpoint is retained by the authenticated host broker.
  appcontainer::Sid internet, local, host;
  if (appcontainer::CapabilitySid(network_policy::kInternetCapability, &internet) != ERROR_SUCCESS ||
      appcontainer::CapabilitySid(network_policy::kLanCapability, &local) != ERROR_SUCCESS) return grants;
  if (appcontainer::CapabilitySid(network_policy::kHostLoopbackCapability, &host) != ERROR_SUCCESS) return grants;
  for (DWORD i = 0; i < groups->GroupCount; ++i) {
    const auto& group = groups->Groups[i];
    if (!(group.Attributes & SE_GROUP_ENABLED) || (group.Attributes & SE_GROUP_USE_FOR_DENY_ONLY)) continue;
    grants.internet |= EqualSid(group.Sid, internet.value) != FALSE;
    grants.private_network |= EqualSid(group.Sid, local.value) != FALSE;
    grants.host_loopback |= EqualSid(group.Sid, host.value) != FALSE;
  }
  return grants;
}
bool HasInternetCapabilities(HANDLE process) { return ReadGrants(process).internet; }

}  // namespace gesher::network_broker
