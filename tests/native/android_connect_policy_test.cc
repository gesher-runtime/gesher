// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The abstract AF_UNIX connect decision, row by row against Android's two
// rules (android-16.0.0_r4, system/sepolicy):
//   private/domain.te:30   allow domain self:unix_stream_socket { create_stream_socket_perms connectto };
//   private/mls:37-38      mlsconstrain unix_stream_socket { connectto }
//                            (l1 eq l2 or t1 == mlstrustedsubject or t2 == mlstrustedsubject);
// with domains and levels from private/seapp_contexts and
// libselinux/src/android/android_seapp.c (set_range_from_level). The row
// numbers are the matrix in DESIGN.md section 3 (PR #862).
//
// Portable: no Windows headers. Built on Linux by
// tools/test_android_connect_policy.py and on Windows by ci.yml
// windows-host-contracts (cl /std:c++17 /W4 /WX).

#include "../../compat/binder/android_connect_policy.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace {

namespace policy = gesher::android_connect;
using policy::AppClass;
using policy::ConnectDecision;
using policy::Domain;
using policy::LaunchPolicy;
using policy::SecurityContext;
using policy::SystemRole;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const std::string& what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL  %s\n", what.c_str());
  }
}

const char* Name(ConnectDecision decision) {
  switch (decision) {
    case ConnectDecision::kAllowed: return "allowed";
    case ConnectDecision::kDeniedTypeEnforcement: return "denied by type enforcement";
    case ConnectDecision::kDeniedMls: return "denied by MLS";
    case ConnectDecision::kDeniedUnauthenticated: return "denied (unauthenticated)";
  }
  return "?";
}

// An installed app of Android user 0: UID 10000 + app id.
SecurityContext App(uint32_t uid, uint16_t seinfo_target_sdk, AppClass app_class = AppClass::kOrdinary) {
  const auto context = policy::ForApplication(uid, LaunchPolicy{app_class, seinfo_target_sdk});
  if (!context) {
    Check(false, "ForApplication accepts uid " + std::to_string(uid));
    return policy::Unauthenticated();
  }
  return *context;
}

void Row(int number, const char* description, const SecurityContext& listener,
         const SecurityContext& connector, ConnectDecision expected) {
  // Both rules are symmetric, so each row is checked in both directions.
  const auto forward = policy::Decide(connector, listener);
  const auto backward = policy::Decide(listener, connector);
  const std::string label = "row " + std::to_string(number) + " (" + description + ")";
  Check(forward == expected, label + ": connector to listener is " + Name(forward) +
                                 ", expected " + Name(expected));
  Check(backward == expected, label + ": listener to connector is " + Name(backward) +
                                  ", expected " + Name(expected));
}

void DomainsFollowSeappContexts() {
  // seapp_contexts 205-211, highest minTargetSdkVersion first.
  struct Expect { uint16_t target; Domain domain; } const ordinary[] = {
      {36, Domain::kUntrustedApp}, {34, Domain::kUntrustedApp}, {33, Domain::kUntrustedApp32},
      {32, Domain::kUntrustedApp32}, {31, Domain::kUntrustedApp30}, {30, Domain::kUntrustedApp30},
      {29, Domain::kUntrustedApp29}, {28, Domain::kUntrustedApp27}, {27, Domain::kUntrustedApp27},
      {26, Domain::kUntrustedApp27}, {25, Domain::kUntrustedApp25}, {1, Domain::kUntrustedApp25},
      {10000, Domain::kUntrustedApp}};
  for (const auto& row : ordinary) {
    Check(App(10050, row.target).domain == row.domain,
          "target SDK " + std::to_string(row.target) + " selects its seapp_contexts domain");
  }
  // isPrivApp= and name= take precedence over minTargetSdkVersion= (precedence rules 5-7).
  Check(App(10060, 34, AppClass::kPrivileged).domain == Domain::kPrivApp, "privileged is priv_app at target 34");
  Check(App(10060, 23, AppClass::kPrivileged).domain == Domain::kPrivApp, "privileged is priv_app at target 23");
  Check(App(10061, 34, AppClass::kGmsCore).domain == Domain::kGmsCoreApp, "GMS name is gmscore_app");
  Check(App(10062, 34, AppClass::kPlatform).domain == Domain::kPlatformApp, "seinfo=platform is platform_app");
  Check(App(99001, 34, AppClass::kIsolated).domain == Domain::kIsolatedApp, "_isolated is isolated_app");
  Check(policy::ForSystemRole(SystemRole::kSystemServer).domain == Domain::kSystemServer, "system_server role");
  Check(policy::ForSystemRole(SystemRole::kShell).domain == Domain::kShell, "shell role");
  Check(policy::ForSystemRole(SystemRole::kServiceManager).domain == Domain::kServiceManager,
        "servicemanager role");
}

void LevelsFollowLevelFrom() {
  // levelFrom=all: s0:c<a&0xff>,c<256+(a>>8&0xff)>,c512,c768 with a = app id (UID - 10000).
  const auto all = App(10000 + 0x1234, 34).level;
  Check(all.count == 4 && all.categories[0] == 0x34 && all.categories[1] == 256 + 0x12 &&
            all.categories[2] == 512 && all.categories[3] == 768,
        "levelFrom=all gives s0:c52,c274,c512,c768 for app id 0x1234");
  // levelFrom=user: s0:c512,c768 for user 0, whatever the app.
  const auto user = App(10000 + 0x1234, 27).level;
  Check(user.count == 2 && user.categories[0] == 512 && user.categories[1] == 768,
        "levelFrom=user gives s0:c512,c768 for user 0");
  Check(App(10001, 25).level == App(10999, 25).level, "levelFrom=user ignores the app id");
  Check(!(App(10001, 34).level == App(10002, 34).level), "levelFrom=all separates app ids");
  // levelFrom=none (system roles): s0, and mlstrustedsubject where the policy says so.
  const auto system = policy::ForSystemRole(SystemRole::kSystemServer);
  Check(system.level.count == 0 && system.mls_trusted, "system_server is s0 and mlstrustedsubject");
  Check(policy::ForSystemRole(SystemRole::kShell).mls_trusted, "shell is mlstrustedsubject");
  Check(!policy::ForSystemRole(SystemRole::kServiceManager).mls_trusted,
        "servicemanager is not mlstrustedsubject");
  Check(!App(10050, 34).mls_trusted && !App(10050, 23, AppClass::kPrivileged).mls_trusted,
        "no app domain is mlstrustedsubject");
}

void Matrix() {
  constexpr auto kAllowed = ConnectDecision::kAllowed;
  constexpr auto kTe = ConnectDecision::kDeniedTypeEnforcement;
  constexpr auto kMls = ConnectDecision::kDeniedMls;
  constexpr auto kUnauthenticated = ConnectDecision::kDeniedUnauthenticated;
  const auto system_server = policy::ForSystemRole(SystemRole::kSystemServer);
  const auto shell = policy::ForSystemRole(SystemRole::kShell);
  const auto service_manager = policy::ForSystemRole(SystemRole::kServiceManager);
  const auto vending = App(10070, 34, AppClass::kPrivileged);
  const auto gms = App(10071, 34, AppClass::kGmsCore);

  Row(1, "one app, two processes", App(10100, 34), App(10100, 34), kAllowed);
  Row(2, "sharedUserId, both target 34", App(10101, 34), App(10101, 34), kAllowed);
  // fixSeInfoLocked gives every member the shared minimum; the launcher supplies it.
  Row(3, "sharedUserId 34 and 25 share target 25", App(10102, 25), App(10102, 25), kAllowed);
  Row(4, "sharedUserId 30 and 28 share target 28", App(10103, 28), App(10103, 28), kAllowed);
  Row(5, "two apps targeting 26 and 27", App(10104, 26), App(10105, 27), kAllowed);
  Row(6, "two apps targeting 23 and 25", App(10106, 23), App(10107, 25), kAllowed);
  Row(7, "26 against 25", App(10108, 26), App(10109, 25), kTe);
  Row(8, "28 against 27", App(10110, 28), App(10111, 27), kMls);
  Row(9, "two apps targeting 34", App(10112, 34), App(10113, 34), kMls);
  Row(10, "34 against 25", App(10114, 34), App(10115, 25), kTe);
  Row(11, "30 against 29", App(10116, 30), App(10117, 29), kTe);
  Row(12, "two non-GMS system addons", vending, App(10072, 30, AppClass::kPrivileged), kAllowed);
  Row(13, "GMS and GSF", gms, App(10073, 30, AppClass::kGmsCore), kAllowed);
  Row(14, "Vending against GMS", vending, gms, kTe);
  Row(15, "GMS against an app targeting 26", gms, App(10118, 26), kTe);
  Row(16, "Vending against an app targeting 23", vending, App(10119, 23), kTe);
  Row(17, "a gms.* process name against GMS", App(10074, 34, AppClass::kGmsCore), gms, kAllowed);
  Row(18, "system_server against an app", system_server, App(10120, 34), kTe);
  Row(18, "system_server against a legacy app", system_server, App(10121, 25), kTe);
  Row(19, "an app against system_server (GMS)", gms, system_server, kTe);
  Row(20, "system_server against itself", system_server, system_server, kAllowed);
  Row(21, "shell against an app", shell, App(10122, 26), kTe);
  Row(21, "shell against system_server", shell, system_server, kTe);
  Row(22, "shell against shell", shell, shell, kAllowed);
  Row(23, "servicemanager against system_server", service_manager, system_server, kTe);
  Row(23, "servicemanager against an app", service_manager, App(10123, 34), kTe);
  Row(23, "servicemanager against itself", service_manager, service_manager, kAllowed);
  Row(24, "two isolated processes", App(99001, 34, AppClass::kIsolated),
      App(99002, 23, AppClass::kIsolated), kAllowed);
  Row(25, "an isolated process against an app", App(99003, 34, AppClass::kIsolated), App(10124, 27), kTe);
  Row(26, "two platform apps", App(10125, 34, AppClass::kPlatform), App(10126, 23, AppClass::kPlatform),
      kAllowed);
  Row(26, "a platform app against priv_app", App(10125, 34, AppClass::kPlatform), vending, kTe);
  Row(27, "two unauthenticated callers", policy::Unauthenticated(), policy::Unauthenticated(), kAllowed);
  Row(28, "unauthenticated against an app", policy::Unauthenticated(), App(10127, 25), kUnauthenticated);
  Row(28, "unauthenticated against system_server", policy::Unauthenticated(), system_server,
      kUnauthenticated);
  Row(28, "unauthenticated against shell", policy::Unauthenticated(), shell, kUnauthenticated);
}

void LaunchPolicyIsValidated() {
  // The launch policy crosses two private wires as one 32-bit word.
  const LaunchPolicy gms{AppClass::kGmsCore, 34};
  const auto round_trip = LaunchPolicy::Unpack(gms.Pack());
  Check(round_trip && round_trip->app_class == AppClass::kGmsCore && round_trip->seinfo_target_sdk == 34,
        "a launch policy survives its wire form");
  Check(!LaunchPolicy::Unpack(0), "an absent launch policy is not a policy");
  // Target SDK 0 is the manifest default of old applications (seinfo keeps it, untrusted_app_25);
  // the nonzero class bits keep it apart from the absent word 0.
  const auto legacy = LaunchPolicy::Unpack(LaunchPolicy{AppClass::kOrdinary, 0}.Pack());
  Check(legacy && legacy->app_class == AppClass::kOrdinary && legacy->seinfo_target_sdk == 0,
        "target SDK 0 is a valid launch policy");
  Check(!LaunchPolicy::Unpack(0), "word 0 stays absent although target SDK 0 is valid");
  Check(!LaunchPolicy::Unpack(30u), "an SDK without a class is not a policy");
  const auto legacy_user = policy::ForApplication(10060, LaunchPolicy{AppClass::kOrdinary, 0});
  Check(legacy_user && legacy_user->domain == policy::Domain::kUntrustedApp25 &&
            legacy_user->level == App(10060, 25).level && legacy_user->level.count == 2,
        "target SDK 0 is untrusted_app_25 with the user level");
  Check(legacy_user && policy::Decide(*legacy_user, App(10060, 25)) == ConnectDecision::kAllowed &&
            policy::Decide(*legacy_user, App(10060, 34)) == ConnectDecision::kDeniedTypeEnforcement,
        "target SDK 0 shares a domain with SDK 25 and not with a modern app");
  Check(!LaunchPolicy::Unpack((9u << 16) | 30u), "an unknown app class is refused");
  Check(!LaunchPolicy::Unpack((1u << 24) | (1u << 16) | 30u), "reserved bits are refused");
  // UID ranges, android_seapp.c: _app is 10000-19999 of a user, _isolated is 99000-99999.
  Check(!policy::ForApplication(1000, LaunchPolicy{AppClass::kOrdinary, 34}), "system UID is not an app");
  Check(!policy::ForApplication(20000, LaunchPolicy{AppClass::kOrdinary, 34}), "SDK sandbox UID is not an app");
  Check(!policy::ForApplication(10050, LaunchPolicy{AppClass::kIsolated, 34}), "isolated class needs an isolated UID");
  Check(!policy::ForApplication(99050, LaunchPolicy{AppClass::kOrdinary, 34}), "isolated UID needs the isolated class");
  Check(!policy::ForApplication(10050, LaunchPolicy{static_cast<AppClass>(9), 34}), "unknown class has no context");
  // A second Android user changes the user categories.
  const auto other_user = policy::ForApplication(110050, LaunchPolicy{AppClass::kOrdinary, 27});
  Check(other_user && other_user->level.categories[0] == 513 && !(other_user->level == App(10050, 27).level),
        "user 1 is s0:c513,c768");
}

}  // namespace

int main() {
  DomainsFollowSeappContexts();
  LevelsFollowLevelFrom();
  Matrix();
  LaunchPolicyIsValidated();
  std::printf("android connect policy: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
