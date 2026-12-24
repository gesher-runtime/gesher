// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Who may connect to a listening abstract AF_UNIX socket in the environment's
// one shared namespace (#733). Android decides it with two SELinux rules
// (android-16.0.0_r4, system/sepolicy), and both must allow it:
//
//   private/domain.te:30  allow domain self:unix_stream_socket { create_stream_socket_perms connectto };
//   private/mls:37-38     mlsconstrain unix_stream_socket { connectto }
//                           (l1 eq l2 or t1 == mlstrustedsubject or t2 == mlstrustedsubject);
//
// No other connectto allow exists between domains Gesher produces, so the
// type-enforcement layer is "same domain". The domain and level come from
// private/seapp_contexts and libselinux's set_range_from_level. Every input
// beyond the UID is a trusted launch policy from Gesher's package manager,
// never a value the guest supplies.
//
// Portable on purpose: the broker and a host test include it unchanged, and
// it must build with cl /std:c++17 /W4 /WX.

#include <cstdint>
#include <optional>

namespace gesher::android_connect {

// The seapp_contexts selectors, besides the UID, that pick an app's domain.
enum class AppClass : uint8_t {
  kOrdinary = 1,    // user=_app: untrusted_app* by the seinfo target SDK
  kPrivileged = 2,  // isPrivApp=true: priv_app (Gesher's verified system addons)
  kGmsCore = 3,     // isPrivApp=true with a GMS name selector: gmscore_app
  kPlatform = 4,    // seinfo=platform: platform_app (Gesher holds no platform key)
  kIsolated = 5,    // user=_isolated: isolated_app (Gesher allocates no isolated UIDs)
};

// What the trusted launcher knows about an app process and Android derives
// from the installed package. For a shared UID the target SDK is the members'
// minimum (SharedUserSetting.fixSeInfoLocked), so every member shares a domain.
struct LaunchPolicy {
  AppClass app_class;
  uint16_t seinfo_target_sdk;

  // One 32-bit word on the private launch wires: class in bits 16-23, SDK in 0-15.
  constexpr uint32_t Pack() const {
    return static_cast<uint32_t>(app_class) << 16 | seinfo_target_sdk;
  }

  // Zero means "no policy"; anything malformed is refused, never guessed. Target
  // SDK 0 is valid (the manifest default of old applications, untrusted_app_25);
  // the class bits are nonzero, so such a word is never the "no policy" zero.
  static constexpr std::optional<LaunchPolicy> Unpack(uint32_t word) {
    const uint32_t app_class = word >> 16;
    const uint32_t target_sdk = word & 0xffff;
    if (app_class < static_cast<uint32_t>(AppClass::kOrdinary) ||
        app_class > static_cast<uint32_t>(AppClass::kIsolated)) {
      return std::nullopt;
    }
    return LaunchPolicy{static_cast<AppClass>(app_class), static_cast<uint16_t>(target_sdk)};
  }
};

enum class Domain : uint8_t {
  kUntrustedApp, kUntrustedApp32, kUntrustedApp30, kUntrustedApp29, kUntrustedApp27,
  kUntrustedApp25, kPrivApp, kGmsCoreApp, kPlatformApp, kIsolatedApp,
  kSystemServer, kServiceManager, kShell,
  // Not an Android domain: a caller with no authenticated identity (DESIGN.md section 6).
  kUnauthenticated,
  // Authenticated application identity with absent or invalid trusted metadata.
  // It must never enter the mutually reachable unauthenticated tooling class.
  kInvalid,
};

// The non-app processes the broker authenticates by role.
enum class SystemRole : uint8_t { kSystemServer, kServiceManager, kShell };

// An MLS level: sensitivity s0 plus up to four categories, in libselinux's order.
struct Level {
  uint8_t count = 0;
  uint16_t categories[4] = {};

  friend constexpr bool operator==(const Level& left, const Level& right) {
    if (left.count != right.count) return false;
    for (uint8_t i = 0; i < left.count; ++i) {
      if (left.categories[i] != right.categories[i]) return false;
    }
    return true;
  }
};

struct SecurityContext {
  Domain domain;
  Level level;
  bool mls_trusted;  // the mlstrustedsubject attribute
};

enum class ConnectDecision : uint8_t {
  kAllowed,
  kDeniedTypeEnforcement,
  kDeniedMls,
  kDeniedUnauthenticated,
};

namespace detail {

constexpr uint32_t kUserOffset = 100000;     // AID_USER_OFFSET
constexpr uint32_t kAppStart = 10000;        // AID_APP_START
constexpr uint32_t kSdkSandboxStart = 20000; // AID_SDK_SANDBOX_PROCESS_START
constexpr uint32_t kIsolatedStart = 99000;   // AID_ISOLATED_START
constexpr uint32_t kIsolatedEnd = 99999;     // AID_ISOLATED_END

enum class LevelFrom : uint8_t { kUser, kAll };

// set_range_from_level (android_seapp.c:691-713).
constexpr Level LevelOf(LevelFrom from, uint32_t user, uint32_t app_id) {
  const auto user_low = static_cast<uint16_t>(512 + (user & 0xff));
  const auto user_high = static_cast<uint16_t>(768 + (user >> 8 & 0xff));
  if (from == LevelFrom::kUser) return Level{2, {user_low, user_high, 0, 0}};
  return Level{4, {static_cast<uint16_t>(app_id & 0xff), static_cast<uint16_t>(256 + (app_id >> 8 & 0xff)),
                   user_low, user_high}};
}

struct Selection {
  Domain domain;
  LevelFrom level_from;
};

// The first matching seapp_contexts line in precedence order (lines 182-211):
// seinfo=, then name=, then isPrivApp=, then the highest minTargetSdkVersion=.
constexpr Selection Select(LaunchPolicy policy) {
  switch (policy.app_class) {
    case AppClass::kIsolated: return {Domain::kIsolatedApp, LevelFrom::kUser};
    case AppClass::kPlatform: return {Domain::kPlatformApp, LevelFrom::kUser};
    case AppClass::kGmsCore: return {Domain::kGmsCoreApp, LevelFrom::kUser};
    case AppClass::kPrivileged: return {Domain::kPrivApp, LevelFrom::kUser};
    case AppClass::kOrdinary: break;
  }
  const uint16_t sdk = policy.seinfo_target_sdk;
  if (sdk >= 34) return {Domain::kUntrustedApp, LevelFrom::kAll};
  if (sdk >= 32) return {Domain::kUntrustedApp32, LevelFrom::kAll};
  if (sdk >= 30) return {Domain::kUntrustedApp30, LevelFrom::kAll};
  if (sdk >= 29) return {Domain::kUntrustedApp29, LevelFrom::kAll};
  if (sdk >= 28) return {Domain::kUntrustedApp27, LevelFrom::kAll};
  if (sdk >= 26) return {Domain::kUntrustedApp27, LevelFrom::kUser};
  return {Domain::kUntrustedApp25, LevelFrom::kUser};
}

}  // namespace detail

// The context an app process runs in, or nullopt when the UID and the class
// disagree (android_seapp.c: _app is 10000-19999 of a user, _isolated is
// 99000-99999) or the class is unknown.
constexpr std::optional<SecurityContext> ForApplication(uint32_t uid, LaunchPolicy policy) {
  if (!LaunchPolicy::Unpack(policy.Pack())) return std::nullopt;
  const uint32_t user = uid / detail::kUserOffset;
  const uint32_t id = uid % detail::kUserOffset;
  const bool isolated = policy.app_class == AppClass::kIsolated;
  const bool in_range = isolated ? id >= detail::kIsolatedStart && id <= detail::kIsolatedEnd
                                 : id >= detail::kAppStart && id < detail::kSdkSandboxStart;
  if (!in_range) return std::nullopt;
  const uint32_t app_id = id - (isolated ? detail::kIsolatedStart : detail::kAppStart);
  const auto selection = detail::Select(policy);
  return SecurityContext{selection.domain, detail::LevelOf(selection.level_from, user, app_id), false};
}

// System roles have levelFrom=none (s0). system_server.te:7 and shell.te:1
// give system_server and shell the mlstrustedsubject attribute.
constexpr SecurityContext ForSystemRole(SystemRole role) {
  switch (role) {
    case SystemRole::kSystemServer: return {Domain::kSystemServer, Level{}, true};
    case SystemRole::kShell: return {Domain::kShell, Level{}, true};
    case SystemRole::kServiceManager: break;
  }
  return {Domain::kServiceManager, Level{}, false};
}

constexpr SecurityContext Unauthenticated() { return {Domain::kUnauthenticated, Level{}, false}; }
constexpr SecurityContext Invalid() { return {Domain::kInvalid, Level{}, false}; }

// May `client` connect to a listener created by `server`? Callers return
// EACCES for every denial, Android's result for a refused connectto.
constexpr ConnectDecision Decide(const SecurityContext& client, const SecurityContext& server) {
  if (client.domain == Domain::kInvalid || server.domain == Domain::kInvalid) {
    return ConnectDecision::kDeniedUnauthenticated;
  }
  const bool client_unauthenticated = client.domain == Domain::kUnauthenticated;
  const bool server_unauthenticated = server.domain == Domain::kUnauthenticated;
  if (client_unauthenticated || server_unauthenticated) {
    return client_unauthenticated && server_unauthenticated ? ConnectDecision::kAllowed
                                                            : ConnectDecision::kDeniedUnauthenticated;
  }
  if (client.domain != server.domain) return ConnectDecision::kDeniedTypeEnforcement;
  if (!(client.level == server.level) && !client.mls_trusted && !server.mls_trusted) {
    return ConnectDecision::kDeniedMls;
  }
  return ConnectDecision::kAllowed;
}

}  // namespace gesher::android_connect
