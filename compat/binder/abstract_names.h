// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// One abstract AF_UNIX namespace per Gesher environment (#733), held by the
// environment's broker. Linux keeps abstract names per network namespace and
// every Android app runs in the initial one, so all apps share one table:
//
//   net/unix/af_unix.c, unix_bind_abstract:  a name already bound -> -EADDRINUSE
//   unix_find_abstract:                      no such name -> -ECONNREFUSED
//   unix_stream_connect:                     not listening -> -ECONNREFUSED,
//                                            then security_unix_stream_connect
//   unix(7): "Abstract sockets automatically disappear when all open
//            references to the socket are closed."
//
// The name is never checked against the caller: collisions are global. Only a
// connect is authorized, by Android's two SELinux rules (android_connect_policy.h),
// between the connecting process and the process that bound the listener.
//
// Portable on purpose: the broker and a host test include it unchanged, and
// it must build with cl /std:c++17 /W4 /WX.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "android_connect_policy.h"

namespace gesher::abstract_names {

// sun_path is 108 bytes; an abstract name is the bytes after its leading NUL.
inline constexpr size_t kMaxNameBytes = 107;

// Who the broker authenticated the caller as.
enum class Caller : uint8_t {
  kUnknown,         // no authenticated identity (DESIGN.md section 6)
  kApplication,     // an enrolled app process, with its UID and launch policy
  kSystemServer,
  kServiceManager,  // service manager and context manager
  kShell,           // the launcher and the operator (Android UID 2000)
};

// The SELinux context Android would give the caller. An app without a valid
// trusted launch policy is invalid and cannot connect to any class, including
// unauthenticated tools or another invalid application.
inline android_connect::SecurityContext ContextOf(Caller caller, uint32_t uid,
                                                  std::optional<android_connect::LaunchPolicy> policy) {
  using android_connect::SystemRole;
  switch (caller) {
    case Caller::kApplication:
      if (policy) {
        if (const auto context = android_connect::ForApplication(uid, *policy)) return *context;
      }
      return android_connect::Invalid();
    case Caller::kSystemServer: return android_connect::ForSystemRole(SystemRole::kSystemServer);
    case Caller::kServiceManager: return android_connect::ForSystemRole(SystemRole::kServiceManager);
    case Caller::kShell: return android_connect::ForSystemRole(SystemRole::kShell);
    case Caller::kUnknown: return android_connect::Unauthenticated();
  }
  return android_connect::Invalid();
}

// connect(2)'s policy step: 0, or -EACCES (Android's result for a denied
// connectto) for any denial.
inline int Authorize(const android_connect::SecurityContext& client,
                     const android_connect::SecurityContext& owner) {
  return android_connect::Decide(client, owner) == android_connect::ConnectDecision::kAllowed ? 0 : -EACCES;
}

// The names bound in one environment. `Endpoint` identifies a bound socket in
// the broker (ordered, copyable). The broker serializes every call.
template <typename Endpoint>
class Registry {
 public:
  struct Resolution {
    int status;  // 0 or -ECONNREFUSED
    Endpoint endpoint;
    android_connect::SecurityContext owner;
  };

  // bind(2). `owner` is the binding process's context, frozen here.
  int Bind(const std::string& name, const Endpoint& endpoint, const android_connect::SecurityContext& owner) {
    if (name.size() > kMaxNameBytes || names_.count(endpoint)) return -EINVAL;
    if (!bindings_.emplace(name, Binding{endpoint, owner, false}).second) return -EADDRINUSE;
    names_.emplace(endpoint, name);
    return 0;
  }

  // listen(2) on a socket that bound an abstract name. False: it has none.
  bool Listen(const Endpoint& endpoint) {
    const auto name = names_.find(endpoint);
    if (name == names_.end()) return false;
    bindings_.at(name->second).listening = true;
    return true;
  }

  // The listener for connect(2), before its policy check (Authorize).
  Resolution Resolve(const std::string& name) const {
    const auto binding = bindings_.find(name);
    if (binding == bindings_.end() || !binding->second.listening) {
      return {-ECONNREFUSED, Endpoint{}, android_connect::Unauthenticated()};
    }
    return {0, binding->second.endpoint, binding->second.owner};
  }

  // The bound socket's last reference is gone. True if it freed a name.
  bool Release(const Endpoint& endpoint) {
    const auto name = names_.find(endpoint);
    if (name == names_.end()) return false;
    bindings_.erase(name->second);
    names_.erase(name);
    return true;
  }

  std::optional<std::string> NameOf(const Endpoint& endpoint) const {
    const auto name = names_.find(endpoint);
    if (name == names_.end()) return std::nullopt;
    return name->second;
  }

  size_t Size() const { return bindings_.size(); }

 private:
  struct Binding {
    Endpoint endpoint;
    android_connect::SecurityContext owner;
    bool listening;
  };
  std::map<std::string, Binding> bindings_;  // by name
  std::map<Endpoint, std::string> names_;    // by bound socket
};

}  // namespace gesher::abstract_names
