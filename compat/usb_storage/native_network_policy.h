// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../binder/loopback_relay.h"
#include "../binder/network_grants.h"
#include "local_proxy_endpoints.h"
#include <memory>
#include <string>
#include <windows.h>

namespace gesher::usb_storage {
// Owns service-side WFP restrictions for native Windows clients (Chromium does
// not use Gesher's POSIX socket API). Rules are committed before network
// capabilities are given to a process and remain after a service crash.
//
// With INTERNET and without the PC-localhost grant, two loopback destinations
// stay reachable so that the desktop user's local content filter keeps
// working (docs/sandbox.md): a TCP connection to exactly an endpoint that
// local_proxies lists (the desktop user's own proxy settings), and a TCP
// connection that a kernel-mode WFP redirector (a transparent filter, or a
// VPN, zero-trust or antivirus client) has redirected to loopback, on any port
// it chose. Other loopback ports and PC addresses stay blocked by these rules;
// what the filter or proxy forwards is up to its own policy.
class NativeNetworkPolicy {
public:
  static DWORD Create(PSID package, PSID private_user, const std::wstring& broker_image,
                      network_policy::Grants grants, HANDLE job,
                      std::unique_ptr<NativeNetworkPolicy> *result,
                      std::shared_ptr<LocalProxyEndpoints> local_proxies = {});
  ~NativeNetworkPolicy();
  static DWORD OwnEndpoint(PSID package,
                           const loopback_relay::Endpoint &endpoint,
                           bool stream, bool acquired);
  // Call only after the authority has stopped every process of this exact
  // installation/profile. Stale crash rules otherwise intentionally remain.
  static DWORD Retire(PSID package);
  NativeNetworkPolicy(const NativeNetworkPolicy &) = delete;
  NativeNetworkPolicy &operator=(const NativeNetworkPolicy &) = delete;

private:
  struct State;
  explicit NativeNetworkPolicy(std::shared_ptr<State> state);
  std::shared_ptr<State> state_;
};
} // namespace gesher::usb_storage
